// Node check of the disc reader and zip writer: node tests/node-test.mjs <iso> <out.zip>
import fs from 'node:fs';
import { openXdvdfs, listFiles, streamFile } from '../lib/xdvdfs.js';
import { ZipWriter } from '../lib/zip.js';

const [iso, outPath] = process.argv.slice(2);
const fd = fs.openSync(iso, 'r');
const size = fs.fstatSync(fd).size;
const file = {
  size,
  slice(a, b) {
    return { async arrayBuffer() {
      const n = Math.max(0, Math.min(b, size) - a);
      const buf = Buffer.alloc(n);
      let got = 0;
      while (got < n) got += fs.readSync(fd, buf, got, n - got, a + got);
      return buf.buffer.slice(buf.byteOffset, buf.byteOffset + n);
    } };
  },
};
const out = fs.openSync(outPath, 'w');
const sink = { async write(b) { fs.writeSync(out, b); }, async close() { fs.closeSync(out); } };
const t0 = Date.now();
const vol = await openXdvdfs(file);
const files = await listFiles(vol);
console.log('partition base', vol.base, 'files', files.length);
const zip = new ZipWriter(sink);
await zip.add('switch/reWW/hello.txt', new TextEncoder().encode('hi\n'));
for (const f of files) await zip.add('switch/reWW/game/' + f.path, streamFile(vol, f));
await zip.close();
console.log('done in', ((Date.now() - t0) / 1000).toFixed(1), 's');
