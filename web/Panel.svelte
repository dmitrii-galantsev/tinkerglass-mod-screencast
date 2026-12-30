<script lang="ts">
  import { onDestroy, onMount } from "svelte";
  import type { PanelClient, PanelStatus } from "#tg/panel";
  import CastHealth from "./CastHealth.svelte";
  import CastView from "./CastView.svelte";
  import Listeners from "./Listeners.svelte";
  import { requestBridge, startPanelCast } from "./panel-cast.ts";
  import type { Cast } from "./cast.ts";
  import { portError, portValue } from "./settings.ts";
  import { Health, type Snapshot } from "./health.ts";
  import { nv12Size, nv12ToRgba } from "./nv12.ts";
  import { PIXFMT, type Format, type Info } from "./wire.ts";

  let { client }: { client: PanelClient } = $props();
  const remote = document.documentElement.dataset.remote === "true";
  const FORMATS: Format[] = ["h264", "nv12"];

  let status = $state<PanelStatus | null>(null);
  let applied = $state(false);
  let format = $state<Format>("h264");
  let scale = $state<1 | 2 | 4>(2);
  let fps = $state(30);
  let cast = $state<Cast | null>(null);
  let info = $state<Info | null>(null);
  let starting = $state(false);
  let note = $state("");
  let error = $state("");
  let networkBusy = $state(false);
  let discovering = $state(false);
  let foundEndpoint = $state("");
  let canvas: HTMLCanvasElement | undefined = $state();
  const health = new Health(true);
  let snap = $state<Snapshot | null>(null);
  let tick: ReturnType<typeof setInterval> | undefined;

  let address = $state("192.168.4.1");
  let lanPort = $state("47802");
  let watching = $state<string | null>(null);

  let destroyed = false;
  let pending: AbortController | null = null;
  let decoding = false;

  const httpPortValue = $derived(portValue(client.manifest.config?.http_port?.default) ?? "47802");

  function refresh() { snap = health.snapshot(); }

  async function readStatus() {
    try { status = await client.status(); } catch (e) { error = e instanceof Error ? e.message : String(e); }
  }

  onMount(() => {
    tick = setInterval(() => { if (snap) refresh(); }, 250);
    void readStatus();
    void (async () => {
      try {
        const savedFormat = await client.getPreference("format");
        if (savedFormat && FORMATS.includes(savedFormat as Format)) format = savedFormat as Format;
        const savedAddress = await client.getPreference("address");
        if (savedAddress) address = savedAddress;
        const savedPort = await client.getPreference("http_port");
        const config: Record<string, string> = await client.getConfig().catch(() => ({}));
        lanPort = portValue(savedPort) ?? portValue(config.http_port) ?? httpPortValue;
      } catch { /* defaults */ }
      if (!destroyed) applied = true;
    })();
  });

  async function draw(data: Uint8Array, i: Info, ptsUs: number) {
    const ctx = canvas?.getContext("2d");
    if (!canvas || !ctx) return;
    if (decoding) { health.skipped(); return; }
    decoding = true;
    try {
      if (canvas.width !== i.w || canvas.height !== i.h) { canvas.width = i.w; canvas.height = i.h; }
      if (data.length !== nv12Size(i.w, i.h)) return;
      const img = new ImageData(i.w, i.h);
      nv12ToRgba(data, i.w, i.h, img.data);
      ctx.putImageData(img, 0, 0);
      health.shown(ptsUs);
    } catch (e) {
      note = `cannot show a frame: ${(e as Error).message}`;
    } finally {
      decoding = false;
    }
  }

  function pick(f: Format) {
    format = f;
    void client.setPreference("format", f).catch(() => {});
  }

  async function startNv12() {
    note = "";
    error = "";
    starting = true;
    health.reset();
    refresh();
    pending = new AbortController();
    try {
      const started = await startPanelCast({
        client, health, want: { format: "nv12", scale, fps },
        onFrame: (data, i, ptsUs) => { if (i.pixfmt === PIXFMT.NV12) void draw(data, i, ptsUs); },
        onLog: (l) => console.info(`screencast: ${l}`),
        signal: pending.signal,
      });
      if (destroyed) { await started.stop("page left"); return; }
      cast = started;
      info = started.info;
      void started.ended.then((why) => { note = `ended: ${why}`; cast = null; info = null; refresh(); });
    } catch (e) {
      error = e instanceof Error ? e.message : String(e);
      refresh();
    } finally {
      starting = false;
      pending = null;
    }
  }

  const stopNv12 = () => cast?.stop("stopped");

  async function serveNetwork() {
    networkBusy = true;
    error = "";
    note = "";
    try {
      const r = await client.launch(0, ["--network"], { replace: false });
      if (r.alreadyRunning) await requestBridge(client, "net", (l) => console.info(`screencast: ${l}`));
      note = "Asked the goggles to serve the cast on the network link.";
    } catch (e) { error = e instanceof Error ? e.message : String(e); }
    finally { networkBusy = false; }
  }

  function watchNetwork() {
    const addr = address.trim();
    if (!addr) { error = "Enter the goggles' address"; return; }
    const port = lanPort.trim();
    if (!/^[1-9]\d{0,4}$/.test(port) || Number(port) > 65535) { error = "The web page port must be 1 to 65535"; return; }
    error = "";
    note = "";
    watching = `http://${addr}:${port}`;
    void client.setPreference("address", addr).catch(() => {});
    void client.setPreference("http_port", port).catch(() => {});
  }

  function stopWatching() { watching = null; }

  async function discoverOnWifi() {
    if (!client.launchHost || discovering) return;
    discovering = true;
    foundEndpoint = "";
    try {
      const { discovery_port: port } = await client.getConfig();
      const program = await client.launchHost(["--find", ...(port && !portError(port) ? [`--discovery-port=${port}`] : [])]);
      const [found, log] = await Promise.all([program.stdout, program.stderr].map((s) => new Response(s).text()));
      foundEndpoint = found.trim() || log.trim().split("\n").at(-1)!;
    } catch (e) {
      foundEndpoint = e instanceof Error ? e.message : String(e);
    } finally {
      discovering = false;
    }
  }

  onDestroy(() => {
    destroyed = true;
    clearInterval(tick);
    pending?.abort();
    void cast?.stop("page left");
    void client.close();
  });
</script>

{#if remote}
  <div class="stack tight">
    {#if error}<p class="small err" role="alert">{error}</p>{/if}
    {#if !status}
      {#if !error}<p role="status">Checking the link…</p>{/if}
    {:else if !status.running}
      <p class="small muted">Start the mods to watch Screen Cast.</p>
    {:else}
      <CastView {client} transport={{ kind: "usb" }} />
    {/if}
  </div>
{:else}
<div class="stack">
  <header class="stack tight">
    <span class="eyebrow">Screen Cast</span>
    <h3>Watch the cast</h3>
    <p class="small muted">Watch over the tinkerglass link (USB or ADB), or switch on Network and watch over Wi-Fi.</p>
  </header>

  {#if error}<p class="small err" role="alert">{error}</p>{/if}
  {#if note}<p class="small muted">{note}</p>{/if}

  {#if status && !status.running}
    <p class="small muted">Start the mods to watch Screen Cast.</p>
  {:else}
    <section class="stack tight" aria-labelledby="screencast-usb">
      <h4 id="screencast-usb">USB or ADB</h4>
      <div class="row small">
        {#if format !== "h264"}
          <label>Size
            <select bind:value={scale} disabled={starting || !!cast}>
              <option value={1}>1440×1080 (full)</option>
              <option value={2}>720×540</option>
              <option value={4}>360×270</option>
            </select>
          </label>
          <label>fps
            <select bind:value={fps} disabled={starting || !!cast}>
              {#each [5, 10, 15, 20, 30] as f (f)}<option value={f}>{f}</option>{/each}
            </select>
          </label>
        {/if}
        <label>Format
          <select value={format} onchange={(e) => pick(e.currentTarget.value as Format)} disabled={starting || !!cast}>
            <option value="h264">H.264 liveview (drone video + OSD)</option>
            <option value="nv12">Drone camera (no OSD, raw)</option>
          </select>
        </label>
      </div>
      <p class="small muted">
        {#if format === "h264"}The goggles' own H.264 liveview: the drone's video with the OSD, as the phone app gets it.{:else}The drone's own camera picture, without OSD or menus, as raw frames (USB 2.0 carries 720×540 at about 28 fps or the full 1440×1080 at about 10).{/if}
      </p>
      {#if format === "h264"}
        {#if applied}
          <CastView {client} transport={{ kind: "usb" }} health />
        {/if}
        <p class="small muted">
          The encoder is DJI's (H.264 High, 20 Mbit/s cap, a key frame every 30 frames) and runs for the phone app whether or not anyone
          watches. Nothing outside the media service can change its bitrate, key-frame interval or size, so this panel has no controls for them.
        </p>
      {:else}
        {#if !cast}
          <div><button class="primary" onclick={startNv12} disabled={starting}>{starting ? "Starting…" : "Start"}</button></div>
        {:else}
          <div class="row">
            <button onclick={stopNv12}>Stop</button>
            {#if info}<span class="small mono">{info.fps} fps asked</span>{/if}
          </div>
        {/if}
        {#if snap}<CastHealth {snap} />{/if}
        <canvas bind:this={canvas} class:hidden={!cast} aria-label="The goggles' video"></canvas>
      {/if}
    </section>
  {/if}

  <section class="stack tight" aria-labelledby="screencast-net">
    <h4 id="screencast-net">Network</h4>
    <p class="small muted">The Network mod's link must be up (More > tinkerglass > Mods > Network). The stream has no password: anyone on that network can watch it.</p>
    <div class="row small">
      <label>Address
        <input type="text" inputmode="decimal" value={address} disabled={networkBusy || !!watching}
          oninput={(e) => { address = e.currentTarget.value; }} />
      </label>
      <label>Page port
        <input type="text" inputmode="numeric" value={lanPort} disabled={networkBusy || !!watching}
          oninput={(e) => { lanPort = e.currentTarget.value; }} />
      </label>
      {#if watching}
        <button onclick={stopWatching}>Close the player</button>
      {:else}
        <button class="primary" onclick={watchNetwork}>Watch on the network</button>
      {/if}
    </div>
    {#if watching}
      {#key watching}
        <CastView {client} transport={{ kind: "lan", base: watching }} health />
      {/key}
      <p class="small muted">Open the phone viewer page: <a href={watching + "/"} target="_blank" rel="noopener noreferrer">{watching}/</a></p>
    {:else}
      <div class="row">
        <button onclick={serveNetwork} disabled={networkBusy}>{networkBusy ? "Starting…" : "Serve on the network"}</button>
      </div>
    {/if}
    <p class="small muted">For a stream in a PC player over the network: <code>tg run screencast --serve</code>, then <code>tg run screencast --discover</code> or <code>--host={address.trim() || "192.168.4.1"}</code>.</p>
    {#if client.launchHost}
      <div class="row small">
        <button onclick={discoverOnWifi} disabled={discovering}>{discovering ? "Searching…" : "Discover on Wi-Fi"}</button>
        {#if foundEndpoint}<span class="muted mono">{foundEndpoint}</span>{/if}
      </div>
    {/if}
  </section>

  <Listeners {client} />
</div>
{/if}

<style>
  .stack { gap: 12px; min-width: 0; }
  .tight { gap: 8px; }
  h3 { margin: 0; }
  h4 { margin: 0; font-size: 15px; }
  .eyebrow { text-transform: uppercase; letter-spacing: 0.08em; font-size: 11px; opacity: 0.7; }
  label { display: inline-flex; gap: 6px; align-items: center; }
  input { min-width: 0; width: 9rem; }
  .hidden { display: none; }
  canvas { max-width: 100%; height: auto; border: 1px solid var(--line, #333); border-radius: 6px; background: #000; }
  .err { color: var(--bad, #c33); }
</style>
