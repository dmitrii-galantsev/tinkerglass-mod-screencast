import assert from "node:assert/strict";
import { test } from "node:test";
import type { Device } from "#tg/core/device.ts";
import { serveNetwork, stopServing } from "../host/serve.ts";

/** Goggles that take a launch request at once and then behave as `after` says. */
function fake(opts: { log: { id: string; text: string }; locked?: boolean; after: (line: string, state: { log: { id: string; text: string }; locked: boolean }) => void }) {
  const state = { log: opts.log, locked: opts.locked ?? false };
  const requests: string[] = [];
  const dev: Device = {
    label: "fake",
    async sh(cmd) {
      if (cmd.startsWith("[ -e")) return { out: "", code: 1 };
      if (cmd.startsWith("printf")) {
        const line = /printf '%s\n' '?([^'>]*?)'? > /.exec(cmd.replace("\\n", "\n"))![1];
        requests.push(line);
        opts.after(line, state);
        return { out: "", code: 0 };
      }
      if (cmd.includes("/menu/launch-host-")) return { out: "", code: 1 };
      if (cmd.includes("/bridge.lock") && cmd.includes("/proc/locks")) return { out: "", code: state.locked ? 0 : 1 };
      if (cmd.startsWith("set -- $(ls -i")) return { out: `${state.log.id}\n${state.log.text}`, code: 0 };
      throw new Error(`unexpected command: ${cmd}`);
    },
    async push() {},
    async pull() { return new Uint8Array(); },
  };
  return { dev, requests };
}

const old = { id: "10", text: "5 not serving: stale\n" };

test("--serve asks for the network and reports where the new bridge listens, ignoring the old log", async () => {
  const { dev, requests } = fake({ log: old, after: (_l, s) => { s.log = { id: "11", text: "1 mode network (asked)\n2 listening on 192.168.4.1 TCP 5000\n" }; } });
  assert.match(await serveNetwork(dev, () => {}, 2000), /on 192\.168\.4\.1:5000 .*--host=192\.168\.4\.1:5000\)/);
  assert.deepEqual(requests, ["screencast --network"]);
});

test("--serve throws the bridge's reason when the network has no link", async () => {
  const { dev } = fake({ log: old, after: (_l, s) => { s.log = { id: "12", text: "1 not serving: the network mod has no link to give (switch Network on)\n" }; } });
  await assert.rejects(serveNetwork(dev, () => {}, 2000), /the network mod has no link to give/);
});

test("--serve does not take an old bridge's log for the answer and times out with the tail", async () => {
  const { dev } = fake({ log: { id: "10", text: "5 listening on 10.0.0.1 TCP 1\n" }, after: () => {} });
  await assert.rejects(serveNetwork(dev, () => {}, 600), /did not start listening/);
});

test("--serve throws at once the reason a launch appended to the running bridge's log", async () => {
  const { dev } = fake({ log: old, after: (_l, s) => { s.log = { id: "10", text: `${old.text}6 not serving: the running Screen Cast bridge does not exit\n` }; } });
  const t0 = Date.now();
  await assert.rejects(serveNetwork(dev, () => {}, 5000), /^Error: the running Screen Cast bridge does not exit$/);
  assert.ok(Date.now() - t0 < 2000);
});

test("--serve refuses a bridge that chose USB (one that predates --network)", async () => {
  const { dev } = fake({ log: old, after: (_l, s) => { s.log = { id: "13", text: "1 mode usb (asked)\n" }; } });
  await assert.rejects(serveNetwork(dev, () => {}, 2000), /does not know --network/);
});

const live = { id: "20", text: "1 mode network\n2 listening on 192.168.4.1 TCP 47800\n3 PC connected: a thread for 10.0.0.2\n" };

test("--serve against a running bridge writes a net request, not a launch, and reports where it listens once it does", async () => {
  const usb = { id: "20", text: "1 mode usb (asked)\n2 waiting for a PC (30 s)\n" };
  const { dev, requests } = fake({ log: usb, locked: true, after: (_l, s) => { setTimeout(() => { s.log = { id: "20", text: `${usb.text}3 listening on 192.168.4.1 TCP 47800\n` }; }, 300); } });
  assert.match(await serveNetwork(dev, () => {}, 3000), /192\.168\.4\.1:47800/);
  assert.deepEqual(requests, ["net"]);
});

test("--serve against a bridge that already serves the network says where, from its log", async () => {
  const { dev, requests } = fake({ log: live, locked: true, after: (_l, s) => { s.log = { id: "20", text: `${live.text}4 net: this bridge already serves the network\n` }; } });
  assert.match(await serveNetwork(dev, () => {}, 3000), /192\.168\.4\.1:47800/);
  assert.deepEqual(requests, ["net"]);
});

test("--serve against a running bridge throws the reason it logged when the network has no link, and times out without one", async () => {
  const usb = { id: "20", text: "1 mode usb (asked)\n" };
  const { dev } = fake({ log: usb, locked: true, after: (_l, s) => { s.log = { id: "20", text: `${usb.text}2 net: the network mod has no link to give (switch Network on)\n` }; } });
  await assert.rejects(serveNetwork(dev, () => {}, 2000), /^Error: the network mod has no link to give/);
  const silent = fake({ log: usb, locked: true, after: () => {} });
  await assert.rejects(serveNetwork(silent.dev, () => {}, 600), /the running bridge did not start listening/);
});

test("--stop waits for the bridge's lock to go, and says so when none held it", async () => {
  const running = fake({ log: old, locked: true, after: (l, s) => { if (l === "screencast --stop") setTimeout(() => { s.locked = false; }, 300); } });
  assert.equal(await stopServing(running.dev, 3000), true);
  assert.deepEqual(running.requests, ["screencast --stop"]);
  const none = fake({ log: old, after: () => {} });
  assert.equal(await stopServing(none.dev, 3000), false);
  const stuck = fake({ log: old, locked: true, after: () => {} });
  await assert.rejects(stopServing(stuck.dev, 500), /did not stop/);
});
