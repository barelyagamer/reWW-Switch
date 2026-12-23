// A streaming ZIP writer (stored, no compression): game data is already
// compressed, and storing keeps the install fast. Entries are written as they
// arrive, CRC in a trailing data descriptor; ZIP64 records are added only where
// a size or offset passes 4 GB, so every common unzipper (Windows, macOS, 7-Zip)
// reads the result.

const CRC_TABLES = (() => {
  const t = Array.from({ length: 8 }, () => new Uint32Array(256));
  for (let i = 0; i < 256; i++) {
    let c = i;
    for (let k = 0; k < 8; k++) c = c & 1 ? 0xEDB88320 ^ (c >>> 1) : c >>> 1;
    t[0][i] = c >>> 0;
  }
  for (let i = 0; i < 256; i++)
    for (let s = 1; s < 8; s++) t[s][i] = (t[s - 1][i] >>> 8) ^ t[0][t[s - 1][i] & 0xFF];
  return t;
})();

export function crc32Update(crc, bytes) {
  const [t0, t1, t2, t3, t4, t5, t6, t7] = CRC_TABLES;
  let c = ~crc >>> 0, i = 0;
  const n = bytes.length, n8 = n & ~7;
  for (; i < n8; i += 8) {
    const a = (bytes[i] | bytes[i + 1] << 8 | bytes[i + 2] << 16 | bytes[i + 3] << 24) ^ c;
    c = t7[a & 0xFF] ^ t6[(a >>> 8) & 0xFF] ^ t5[(a >>> 16) & 0xFF] ^ t4[a >>> 24] ^
        t3[bytes[i + 4]] ^ t2[bytes[i + 5]] ^ t1[bytes[i + 6]] ^ t0[bytes[i + 7]];
  }
  for (; i < n; i++) c = t0[(c ^ bytes[i]) & 0xFF] ^ (c >>> 8);
  return ~c >>> 0;
}

const MAX32 = 0xFFFFFFFF;
const enc = new TextEncoder();

function dosDateTime(d) {
  const time = (d.getHours() << 11) | (d.getMinutes() << 5) | (d.getSeconds() >> 1);
  const date = ((d.getFullYear() - 1980) << 9) | ((d.getMonth() + 1) << 5) | d.getDate();
  return { time, date };
}

class Bytes {
  constructor(n) { this.u8 = new Uint8Array(n); this.dv = new DataView(this.u8.buffer); this.p = 0; }
  u16(v) { this.dv.setUint16(this.p, v, true); this.p += 2; return this; }
  u32(v) { this.dv.setUint32(this.p, v >>> 0, true); this.p += 4; return this; }
  u64(v) { this.dv.setBigUint64(this.p, BigInt(v), true); this.p += 8; return this; }
  bytes(b) { this.u8.set(b, this.p); this.p += b.length; return this; }
}

export class ZipWriter {
  // sink: { write(Uint8Array) -> Promise, close() -> Promise }
  constructor(sink) {
    this.sink = sink;
    this.offset = 0;
    this.entries = [];
    this.stamp = dosDateTime(new Date());
  }

  async _out(bytes) {
    await this.sink.write(bytes);
    this.offset += bytes.length;
  }

  // chunks: an async iterable of Uint8Array (or a single Uint8Array).
  async add(path, chunks, onBytes) {
    const name = enc.encode(path);
    const start = this.offset;
    const head = new Bytes(30 + name.length)
      .u32(0x04034b50).u16(45).u16(0x0808)          // version, flags: descriptor + UTF-8
      .u16(0).u16(this.stamp.time).u16(this.stamp.date)
      .u32(0).u32(0).u32(0)                        // crc and sizes follow the data
      .u16(name.length).u16(0).bytes(name);
    await this._out(head.u8);
    let crc = 0, size = 0;
    const iter = chunks instanceof Uint8Array ? [chunks] : chunks;
    for await (const c of iter) {
      crc = crc32Update(crc, c);
      size += c.length;
      await this._out(c);
      if (onBytes) onBytes(c.length);
    }
    const big = size >= MAX32;
    const desc = new Bytes(big ? 24 : 16).u32(0x08074b50).u32(crc);
    if (big) desc.u64(size).u64(size); else desc.u32(size).u32(size);
    await this._out(desc.u8);
    this.entries.push({ name, crc, size, start });
  }

  async close() {
    const cdStart = this.offset;
    for (const e of this.entries) {
      const needSize = e.size >= MAX32, needOff = e.start >= MAX32;
      const extraLen = (needSize || needOff) ? 4 + (needSize ? 16 : 0) + (needOff ? 8 : 0) : 0;
      const b = new Bytes(46 + e.name.length + extraLen)
        .u32(0x02014b50).u16(45).u16(45).u16(0x0808).u16(0)
        .u16(this.stamp.time).u16(this.stamp.date).u32(e.crc)
        .u32(needSize ? MAX32 : e.size).u32(needSize ? MAX32 : e.size)
        .u16(e.name.length).u16(extraLen).u16(0).u16(0).u16(0).u32(0)
        .u32(needOff ? MAX32 : e.start).bytes(e.name);
      if (extraLen) {
        b.u16(0x0001).u16(extraLen - 4);
        if (needSize) b.u64(e.size).u64(e.size);
        if (needOff) b.u64(e.start);
      }
      await this._out(b.u8);
    }
    const cdSize = this.offset - cdStart;
    const n = this.entries.length;
    if (n >= 0xFFFF || cdStart >= MAX32 || cdSize >= MAX32) {
      const z64 = this.offset;
      await this._out(new Bytes(56).u32(0x06064b50).u64(44).u16(45).u16(45).u32(0).u32(0)
        .u64(n).u64(n).u64(cdSize).u64(cdStart).u8);
      await this._out(new Bytes(20).u32(0x07064b50).u32(0).u64(z64).u32(1).u8);
    }
    await this._out(new Bytes(22).u32(0x06054b50).u16(0).u16(0)
      .u16(Math.min(n, 0xFFFF)).u16(Math.min(n, 0xFFFF))
      .u32(Math.min(cdSize, MAX32)).u32(Math.min(cdStart, MAX32)).u16(0).u8);
    await this.sink.close();
  }
}
