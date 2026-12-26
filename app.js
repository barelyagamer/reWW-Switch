// Warrior Within (reWW) web installer: the player's own Prince of Persia: Warrior Within
// (Xbox) disc image in, one zip for the Switch SD card out. Runs entirely in
// the browser; nothing is uploaded. The zip holds:
//   switch/reWW/WarriorWithin.nro   the port (prebuilt, from payload/)
//   switch/reWW/game/...         every file of the player's disc
//   switch/reWW/shadercache/...  shaders built ahead of time (payload/), so
//                                 the Switch never stops to build one in play
import { openXdvdfs, listFiles, readFile, streamFile } from './lib/xdvdfs.js';
import { ZipWriter } from './lib/zip.js';

const RETAIL_XBE_SHA256 = '8747a4104eb359dc76c410770fa2f3f64b547077a26e8ea308b2bccfc964599c';
const ZIP_NAME = 'WarriorWithin-switch.zip';
const $ = (id) => document.getElementById(id);

function log(msg, cls) {
  const li = document.createElement('li');
  li.textContent = msg;
  if (cls) li.className = cls;
  $('log').appendChild(li);
  li.scrollIntoView({ block: 'nearest' });
}

function hex(buf) {
  return [...new Uint8Array(buf)].map((b) => b.toString(16).padStart(2, '0')).join('');
}

async function sha256(bytes) {
  return hex(await crypto.subtle.digest('SHA-256', bytes));
}

function mb(n) { return (n / 1048576).toFixed(0) + ' MB'; }

// -- Where the zip goes -------------------------------------------------------

// Chrome/Edge: write straight to a file the player picks. Writes are batched
// into 8 MB blocks so the disc streams at full speed.
async function fileSink() {
  const handle = await window.showSaveFilePicker({
    suggestedName: ZIP_NAME,
    types: [{ description: 'Zip archive', accept: { 'application/zip': ['.zip'] } }],
  });
  const w = await handle.createWritable();
  return batched({ write: (b) => w.write(b), close: () => w.close(), abort: () => w.abort() });
}

// Firefox/Safari: a service worker turns a stream into an ordinary download.
async function downloadSink() {
  const reg = await navigator.serviceWorker.register('./sw.js', { scope: './' });
  await navigator.serviceWorker.ready;
  const sw = reg.active || navigator.serviceWorker.controller;
  const id = Math.random().toString(36).slice(2);
  const chan = new MessageChannel();
  let wake = null, credit = 0;
  let known;
  const taken = new Promise((r) => (known = r));
  chan.port1.onmessage = (e) => {
    if (e.data === 'known') known();
    else if (e.data === 'pull') { credit++; if (wake) { wake(); wake = null; } }
  };
  sw.postMessage({ type: 'stream', id, name: ZIP_NAME }, [chan.port2]);
  // The worker must know the download before the browser asks for it. A worker left from an earlier visit
  // does not answer: two seconds are enough for it.
  await Promise.race([taken, new Promise((r) => setTimeout(r, 2000))]);
  const frame = document.createElement('iframe');
  frame.hidden = true;
  frame.src = `./__reww_download__/${id}/${ZIP_NAME}`;
  document.body.appendChild(frame);
  const sink = {
    async write(b) {
      while (credit <= 0) await new Promise((r) => (wake = r));
      credit--;
      const copy = b.slice();
      chan.port1.postMessage(copy, [copy.buffer]);
    },
    async close() { chan.port1.postMessage('end'); },
    async abort() { chan.port1.postMessage('abort'); },
  };
  return batched(sink);
}

function batched(sink, size = 8 << 20) {
  let buf = new Uint8Array(size), fill = 0;
  return {
    async write(b) {
      let p = 0;
      while (p < b.length) {
        const n = Math.min(size - fill, b.length - p);
        buf.set(b.subarray(p, p + n), fill);
        fill += n; p += n;
        if (fill === size) { await sink.write(buf); buf = new Uint8Array(size); fill = 0; }
      }
    },
    async close() { if (fill) await sink.write(buf.subarray(0, fill)); await sink.close(); },
    abort: () => sink.abort && sink.abort(),
  };
}

// -- The install --------------------------------------------------------------

async function fetchChecked(path, want) {
  const r = await fetch(path, { cache: 'no-cache' });
  if (!r.ok) throw new Error(`Could not download ${path} (${r.status}).`);
  const bytes = new Uint8Array(await r.arrayBuffer());
  if (want && (await sha256(bytes)) !== want) throw new Error(`${path} is damaged (checksum mismatch). Reload the page and try again.`);
  return bytes;
}

async function install(isoFile) {
  $('go').disabled = true;
  $('iso').disabled = true;
  $('pick').classList.add('busy');
  $('log').textContent = '';
  $('bar').value = 0;
  $('pct').textContent = '';
  const report = [];
  const note = (m, cls) => { log(m, cls); report.push(m); };
  let sink = null;
  try {
    // Ask where to save first: the browser allows the save box only right after the click.
    if (window.showSaveFilePicker) sink = await fileSink();
    note(`Disc image: ${isoFile.name} (${mb(isoFile.size)})`);
    const vol = await openXdvdfs(isoFile);
    note(vol.base ? 'Full disc image (redump) found.' : 'Xbox disc image (XISO) found.');
    const files = await listFiles(vol);
    const xbe = files.find((f) => f.path.toLowerCase() === 'default.xbe');
    if (!xbe) throw new Error('No default.xbe on this disc: is it Prince of Persia: Warrior Within for the Xbox?');
    const hash = await sha256(await readFile(vol, xbe));
    if (hash !== RETAIL_XBE_SHA256)
      throw new Error('This is not the supported Warrior Within disc. Supported: Prince of Persia - Warrior Within ' +
        '(USA, Europe) (En,Fr,De,Es,It) for the original Xbox. Your default.xbe has SHA-256 ' + hash + '.');
    note('Warrior Within for Xbox (USA, Europe) confirmed.', 'ok');

    const manifest = await (await fetch('./payload/manifest.json', { cache: 'no-cache' })).json();
    note(`Warrior Within port ${manifest.version}: ${manifest.files.length} port files to add.`);

    if (!sink) sink = await downloadSink();
    const zip = new ZipWriter(sink);
    const total = files.reduce((s, f) => s + f.size, 0) + manifest.files.reduce((s, f) => s + f.size, 0);
    let done = 0;
    const tick = (n) => {
      done += n;
      $('bar').value = done / total;
      $('pct').textContent = `${((done / total) * 100).toFixed(1)}%  (${mb(done)} of ${mb(total)})`;
    };

    for (const f of manifest.files) {
      const bytes = await fetchChecked('./payload/' + encodeURI(f.path), f.sha256);
      await zip.add('switch/reWW/' + f.path, bytes, tick);
    }
    note('Port and prebuilt shaders added.', 'ok');
    for (const f of files) {
      await zip.add('switch/reWW/game/' + f.path, streamFile(vol, f), tick);
    }
    note(`${files.length} game files copied from your disc.`, 'ok');
    const readme = new TextEncoder().encode(
      'Warrior Within for Nintendo Switch\r\n\r\n' +
      'Copy the "switch" folder of this zip to the root of your SD card (merge it with\r\n' +
      'the "switch" folder already there). Hold R while you start any installed game to open\r\n' +
      'the Homebrew Menu with full memory, then start Warrior Within. The first start takes\r\n' +
      'about 7 minutes.\r\n\r\n' +
      report.join('\r\n') + '\r\n');
    await zip.add('switch/reWW/INSTALL-REPORT.txt', readme, tick);
    await zip.close();
    $('bar').value = 1;
    note('Done. Now follow step 3 to copy it to your SD card.', 'ok');
  } catch (e) {
    if (sink && sink.abort) { try { await sink.abort(); } catch (_) {} }
    if (e && e.name === 'AbortError') { note('Cancelled.'); return; }
    note(e.message || String(e), 'err');
    console.error(e);
  } finally {
    $('iso').disabled = false;
    $('pick').classList.remove('busy');
    $('go').disabled = !$('iso').files.length;
  }
}

$('iso').addEventListener('change', () => {
  const f = $('iso').files[0];
  $('go').disabled = !f;
  $('picked').textContent = f ? `${f.name} (${mb(f.size)})` : 'Nothing chosen yet.';
  $('picked').className = f ? 'set' : '';
});
$('go').addEventListener('click', () => install($('iso').files[0]));
if (!window.showSaveFilePicker && !('serviceWorker' in navigator))
  log('This browser cannot save large files. Use Chrome, Edge, Firefox or Safari.', 'err');
