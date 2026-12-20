// Water Monitor service worker: shows push notifications and keeps the last
// copy of the status page for when the phone is offline.

const CACHE = "water-monitor-v1";
const ASSETS = [
  "/icons/icon-192.png",
  "/icons/badge-96.png",
  "/icons/favicon-32.png",
];

self.addEventListener("install", (event) => {
  event.waitUntil(caches.open(CACHE).then((cache) => cache.addAll(ASSETS)));
  self.skipWaiting();
});

self.addEventListener("activate", (event) => {
  event.waitUntil(
    caches.keys()
      .then((keys) => Promise.all(keys.filter((k) => k !== CACHE).map((k) => caches.delete(k))))
      .then(() => self.clients.claim())
  );
});

self.addEventListener("fetch", (event) => {
  const request = event.request;
  if (request.method !== "GET") return;
  const url = new URL(request.url);
  if (url.origin !== self.location.origin) return;

  // Status page: always try the network first so data is fresh, and fall
  // back to the last copy when offline
  if (request.mode === "navigate" && url.pathname === "/status") {
    event.respondWith(
      fetch(request)
        .then((response) => {
          if (response.ok && !url.search) {
            const copy = response.clone();
            caches.open(CACHE).then((cache) => cache.put("/status", copy));
          }
          return response;
        })
        .catch(() => caches.match("/status").then((cached) => cached || Response.error()))
    );
    return;
  }

  if (url.pathname.startsWith("/icons/")) {
    event.respondWith(caches.match(request).then((cached) => cached || fetch(request)));
  }
});

self.addEventListener("push", (event) => {
  let data;
  try {
    data = event.data.json();
  } catch (_) {
    data = { title: "Water Monitor", body: event.data ? event.data.text() : "" };
  }
  event.waitUntil(
    self.registration.showNotification(data.title || "Water Monitor", {
      body: data.body || "",
      // Same tag replaces the previous one, so "stopped" replaces "started"
      tag: data.tag || "water",
      renotify: true,
      icon: "/icons/icon-192.png",
      badge: "/icons/badge-96.png",
      data: { url: data.url || "/status" },
    })
  );
});

self.addEventListener("notificationclick", (event) => {
  event.notification.close();
  const target = (event.notification.data && event.notification.data.url) || "/status";
  event.waitUntil(
    self.clients.matchAll({ type: "window", includeUncontrolled: true }).then((windows) => {
      for (const win of windows) {
        if (new URL(win.url).pathname === "/status" && "focus" in win) {
          win.navigate(target).catch(() => {});
          return win.focus();
        }
      }
      return self.clients.openWindow(target);
    })
  );
});
