// The secure page (web/viewer/remote.ts): where its goggles are, who is sent to it, what the browser allows.
import assert from "node:assert/strict";
import { readFileSync } from "node:fs";
import { test } from "node:test";
import contract from "../contract.json" with { type: "json" };
import { goggles, outdated, permission, securePage, VERSION } from "../web/viewer/remote.ts";

const PAGE = "https://site.example/cast/";
const ANDROID = "Mozilla/5.0 (Linux; Android 10; K) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/160.0.0.0 Mobile Safari/537.36";
const IPHONE = "Mozilla/5.0 (iPhone; CPU iPhone OS 18_7 like Mac OS X) AppleWebKit/605.1.15 (KHTML, like Gecko) Version/27.3 Mobile/15E148 Safari/604.1";

const nobody = () => Promise.reject(new Error("404"));
const at = async (hash: string, protocol = "https:", secure = true, own: () => Promise<{ app: string }> = nobody) => (await goggles({ protocol, hash }, secure, own)).base;

test("the page from the goggles asks them, the one from a site asks the hotspot's address", async () => {
  assert.equal(await at("", "http:", false), "");
  assert.equal(await at("#goggles=10.0.0.5", "http:", false), "", "only a secure page is told where to look");
  assert.equal(await at(""), "http://192.168.4.1:47802");
  assert.equal(await at("#mse"), "http://192.168.4.1:47802");
  assert.deepEqual((await goggles({ protocol: "https:", hash: "" }, true, nobody)).init, { targetAddressSpace: "local" });
});

test("on localhost it is a site's page, unless a test server answers as the bridge there", async () => {
  const bridge = async () => ({ app: "screencast" });
  assert.equal(await at("", "http:"), "http://192.168.4.1:47802");
  assert.equal(await at("", "http:", true, async () => ({ app: "other" })), "http://192.168.4.1:47802");
  assert.equal(await at("", "http:", true, bridge), "");
  assert.equal(await at("#goggles=10.0.0.5", "http:", true, bridge), "http://10.0.0.5:47802", "the link decides");
});

test("a link names other goggles by a private address only", async () => {
  assert.equal(await at("#goggles=192.168.68.50"), "http://192.168.68.50:47802");
  assert.equal(await at("#goggles=10.1.2.3:8080"), "http://10.1.2.3:8080");
  assert.equal(await at("#goggles=172.31.0.9"), "http://172.31.0.9:47802");
  for (const bad of ["8.8.8.8", "172.32.0.1", "192.168.1", "192.168.1.256", "evil.example", "192.168.1.1.evil.example", "192.168.1.1:0", "192.168.1.1:99999",
    "192.168.1.1:80/x", "192.168.1.1@evil.example", "127.0.0.1"])
    assert.equal(await at(`#goggles=${bad}`), "http://192.168.4.1:47802", bad);
});

test("Chrome without a decoder is sent to the secure page, with the address when it is not the hotspot's", async () => {
  const from = (hostname: string, port: string, ua = ANDROID, decoder = false, protocol = "http:") => securePage({ protocol, hostname, port }, ua, decoder, PAGE);
  assert.equal(from("192.168.4.1", "47802"), PAGE);
  assert.equal(from("192.168.68.50", "47802"), `${PAGE}#goggles=192.168.68.50`);
  assert.equal(from("192.168.68.50", "8080"), `${PAGE}#goggles=192.168.68.50:8080`);
  assert.equal(from("192.168.4.1", "47802", ANDROID, true), null, "it plays here already");
  assert.equal(from("192.168.4.1", "47802", IPHONE), null);
  assert.equal(from("192.168.4.1", "47802", ANDROID.replace("160", "141")), null, "before Chrome asked");
  assert.equal(from("192.168.4.1", "47802", ANDROID.replace("K)", "K; wv)").replace("Chrome/", "Version/4.0 Chrome/")), null, "a sign-in window");
  for (const other of [ANDROID.replace("Chrome/", "SamsungBrowser/29.0 Chrome/"), `${ANDROID} EdgA/160.0.0.0`, `${ANDROID} OPR/90.0.0.0`,
    "Mozilla/5.0 (Android 17; Mobile; rv:150.0) Gecko/150.0 Firefox/150.0"]) assert.equal(from("192.168.4.1", "47802", other), null, other);
  assert.equal(from("site.example", "", ANDROID, false, "https:"), null);
  const link = new URL(from("192.168.68.50", "8080")!);
  assert.equal(await at(link.hash), "http://192.168.68.50:8080", "the link leads back");
  assert.equal(securePage({ protocol: "http:", hostname: "192.168.4.1", port: "47802" }, ANDROID, false, ""), null, "no such page");
});

test("the contract's secure page, if it has one, is on a site the bridge answers", () => {
  const page = contract.viewer.secure_page;
  if (page) assert.ok(contract.viewer.origins.includes(new URL(page).origin));
});

test("a kept page knows when the goggles are newer", () => {
  assert.equal(VERSION, (JSON.parse(readFileSync(new URL("../mod.json", import.meta.url), "utf8")) as { version: string }).version);
  for (const [theirs, ours, old] of [["0.10.6", "0.10.5", true], ["0.11.0", "0.10.9", true], ["1.0.0", "0.99.99", true], ["0.10.10", "0.10.9", true],
    ["0.10.5", "0.10.5", false], ["0.10.4", "0.10.5", false], ["0.9.9", "0.10.0", false], ["0.10.5+tg.1", "0.10.5", false], ["", "0.10.5", false]] as const)
    assert.equal(outdated(theirs, ours), old, `${theirs} ${ours}`);
});

test("the permission under its new name, its old one, or unknown", async () => {
  const browser = (known: Record<string, string>) => async (name: string) => {
    if (!(name in known)) throw new TypeError(name);
    return { state: known[name] } as PermissionStatus;
  };
  assert.equal(await permission(browser({ "local-network": "denied", "local-network-access": "granted" })), "denied");
  assert.equal(await permission(browser({ "local-network-access": "granted" })), "granted");
  assert.equal(await permission(browser({})), "unknown");
});
