// Turns the zip the page writes into an ordinary browser download, for
// browsers without the "save to file" API (Firefox, Safari). The page posts
// chunks through a MessageChannel; this worker answers a fetch of
// ./__reww_download__/<id>/<name> with a stream of those chunks.
const pending = new Map();

self.addEventListener('install', () => self.skipWaiting());
self.addEventListener('activate', (e) => e.waitUntil(self.clients.claim()));

self.addEventListener('message', (e) => {
  if (!e.data || e.data.type !== 'stream') return;
  pending.set(e.data.id, { port: e.ports[0], name: e.data.name });
  e.ports[0].postMessage('known');
});

self.addEventListener('fetch', (e) => {
  const m = new URL(e.request.url).pathname.match(/__reww_download__\/([^/]+)\//);
  if (!m) return;
  const job = pending.get(m[1]);
  if (!job) return;
  pending.delete(m[1]);
  const { port, name } = job;
  const stream = new ReadableStream({
    start(ctrl) {
      port.onmessage = (ev) => {
        if (ev.data === 'end') ctrl.close();
        else if (ev.data === 'abort') ctrl.error(new Error('cancelled'));
        else ctrl.enqueue(new Uint8Array(ev.data));
      };
    },
    pull() { port.postMessage('pull'); },
    cancel() { port.postMessage('abort'); },
  }, { highWaterMark: 2 });
  e.respondWith(new Response(stream, {
    headers: {
      'Content-Type': 'application/zip',
      'Content-Disposition': `attachment; filename="${name}"`,
    },
  }));
});
