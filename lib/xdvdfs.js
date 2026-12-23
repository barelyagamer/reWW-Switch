// Read an Xbox disc image (XDVDFS) straight from a File, in the browser.
// Handles a plain XISO (filesystem at the start) and full redump images
// (XGD1/XGD2/XGD3, filesystem after the video partition). Nothing is copied
// into memory beyond the directory tables and the bytes asked for.

const SECTOR = 2048;
const MAGIC = 'MICROSOFT*XBOX*MEDIA';
// Where the game partition starts in the image kinds in use.
const PARTITION_OFFSETS = [0, 0x18300000, 0x0FD90000, 0x02080000];

async function readBytes(file, offset, length) {
  return new Uint8Array(await file.slice(offset, offset + length).arrayBuffer());
}

function ascii(bytes) {
  let s = '';
  for (const b of bytes) s += String.fromCharCode(b);
  return s;
}

export async function openXdvdfs(file) {
  for (const base of PARTITION_OFFSETS) {
    if (base + 33 * SECTOR > file.size) continue;
    const vd = await readBytes(file, base + 32 * SECTOR, SECTOR);
    if (ascii(vd.subarray(0, 20)) !== MAGIC) continue;
    if (ascii(vd.subarray(2028, 2048)) !== MAGIC) continue;
    const dv = new DataView(vd.buffer, vd.byteOffset, vd.byteLength);
    return {
      file,
      base,
      rootSector: dv.getUint32(20, true),
      rootSize: dv.getUint32(24, true),
    };
  }
  throw new Error('This file is not an Xbox disc image (no XDVDFS volume found).');
}

// Every file on the disc, depth first: { path: 'MEDIA/x.bf', offset, size }.
export async function listFiles(vol) {
  const out = [];
  async function walkDir(sector, size, prefix) {
    if (!size) return;
    const table = await readBytes(vol.file, vol.base + sector * SECTOR, size);
    const dv = new DataView(table.buffer, table.byteOffset, table.byteLength);
    const seen = new Set();
    const stack = [0];
    const dirs = [];
    while (stack.length) {
      const off = stack.pop();
      if (off + 14 > table.length || seen.has(off)) continue;
      seen.add(off);
      const left = dv.getUint16(off, true);
      const right = dv.getUint16(off + 2, true);
      if (left === 0xFFFF && right === 0xFFFF) continue;   // sector padding
      const start = dv.getUint32(off + 4, true);
      const length = dv.getUint32(off + 8, true);
      const attr = table[off + 12];
      const nameLen = table[off + 13];
      const name = ascii(table.subarray(off + 14, off + 14 + nameLen));
      if (left) stack.push(left * 4);
      if (right) stack.push(right * 4);
      if (!name || name.includes('/') || name.includes('\\') || name === '.' || name === '..')
        throw new Error('Unexpected file name on the disc: ' + JSON.stringify(name));
      const path = prefix + name;
      if (attr & 0x10) dirs.push([start, length, path + '/']);
      else out.push({ path, offset: vol.base + start * SECTOR, size: length });
    }
    for (const [s, l, p] of dirs) await walkDir(s, l, p);
  }
  await walkDir(vol.rootSector, vol.rootSize, '');
  out.sort((a, b) => a.offset - b.offset);   // read the disc front to back
  return out;
}

export async function readFile(vol, entry) {
  return readBytes(vol.file, entry.offset, entry.size);
}

// Stream a file's bytes in chunks: for await (const chunk of streamFile(...)).
export async function* streamFile(vol, entry, chunk = 8 << 20) {
  for (let pos = 0; pos < entry.size; pos += chunk) {
    yield await readBytes(vol.file, entry.offset + pos, Math.min(chunk, entry.size - pos));
  }
}
