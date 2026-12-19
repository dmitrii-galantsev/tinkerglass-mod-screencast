<script lang="ts">
  // The network listener settings, each saved once it passes portError: the bridge uses the default for anything else.
  import { onDestroy } from "svelte";
  import type { PanelClient } from "#tg/panel";
  import manifest from "../mod.json" with { type: "json" };
  import { portError } from "./settings.ts";

  let { client }: { client: PanelClient } = $props();
  type Port = "port" | "discovery_port" | "http_port";
  const c = manifest.config;
  let stored = $state<Record<string, string>>({});
  /** text being typed, or left refused */
  let typed = $state<Partial<Record<Port, string>>>({});
  let busy = $state(false);
  let error = $state("");
  let alive = true;

  let reads = 0;
  async function readConfig() {
    const read = ++reads;
    try {
      const all = await client.getConfig();
      if (alive && read === reads) stored = all;
    } catch (e) { if (alive) error = e instanceof Error ? e.message : String(e); }
  }
  void readConfig();
  const poll = setInterval(() => void readConfig(), 5000);
  onDestroy(() => { alive = false; clearInterval(poll); });

  const value = (k: Port) => typed[k] ?? stored[k] ?? c[k].default;
  const discovery = $derived((stored.discovery ?? (c.discovery.default ? "1" : "0")) !== "0");

  async function save(k: string, v: string) {
    if (busy) return;
    busy = true;
    error = "";
    try {
      await client.setConfig({ [k]: v });
      stored = { ...stored, [k]: v };
      void readConfig();
    } catch (e) { error = e instanceof Error ? e.message : String(e); }
    finally { busy = false; }
  }
  function left(k: Port, v: string) {
    typed[k] = v;
    if (portError(v)) return;
    void save(k, v).then(() => { if (typed[k] === v) delete typed[k]; });
  }
</script>

<div class="stack tight listeners">
  {#each [["port", c.port], ["discovery_port", c.discovery_port], ["http_port", c.http_port]] as const as [k, f] (k)}
    {@const err = typed[k] !== undefined ? portError(typed[k]) : null}
    <label class="small">{f.label}
      <input id="screencast-{k}" type="text" inputmode="numeric" value={value(k)} disabled={busy} aria-invalid={!!err}
        oninput={(e) => { typed[k] = e.currentTarget.value; }} onchange={(e) => left(k, e.currentTarget.value)} />
      {#if err}<span class="err">Not saved: {err}.</span>{:else}<span class="muted">{f.help}</span>{/if}
    </label>
  {/each}
  <label class="small check"><input type="checkbox" checked={discovery} disabled={busy}
    onchange={(e) => {
      const box = e.currentTarget;
      // a refused write leaves `stored` as it was, and Svelte does not reassign an unchanged `checked`
      void save("discovery", box.checked ? "1" : "0").then(() => { box.checked = discovery; });
    }} /> {c.discovery.label}</label>
  <span class="small muted">{c.discovery.help}</span>
  {#if error}<span class="small err" role="alert">{error}</span>{/if}
</div>

<style>
  .listeners label { display: flex; flex-direction: column; gap: 4px; }
  .listeners label.check { flex-direction: row; align-items: center; }
  .err { color: var(--bad, #c33); }
</style>
