// The secure page without internet: on the goggles' hotspot there is none. The kept page opens at once, and a
// newer one is fetched beside it for the next time.
const CACHE = "screencast-secure";
const PAGE = new URL("./", self.location.href).href;

const renew = async () => {
  const fresh = await fetch(PAGE, { cache: "no-cache" });
  if (fresh.ok && !fresh.redirected) await (await caches.open(CACHE)).put(PAGE, fresh);
};

self.addEventListener("install", (e) => e.waitUntil(renew().then(() => self.skipWaiting())));
self.addEventListener("activate", (e) => e.waitUntil(self.clients.claim()));
self.addEventListener("fetch", (e) => {
  if (e.request.mode !== "navigate" || e.request.url.split(/[?#]/)[0] !== PAGE) return;
  e.waitUntil(renew().catch(() => {}));
  e.respondWith(caches.open(CACHE).then(async (c) => await c.match(PAGE) ?? fetch(e.request)));
});
