#!/usr/bin/env python3
"""PGO, step 2 of 3 (see port/switch/CMakeLists.txt, RESOT_PGO).

Turns the stream(s) the instrumented NRO wrote (sdmc:/switch/rePOP/pgo/rePOP_pgo_<N>.stream, pgo_switch.c) into
.gcda files in the profile folder (gcov-tool merge-stream, which adds sessions together), then fills in their object
summary: __gcov_info_to_gcda writes it as zero (runs = 0, sum_max = 0), and -fprofile-use derives its hot and
never-executed thresholds from it, so with zeros every block would count as hot. Method and summary format from the
Renut 360 ports (renut_nx_ultimate_base tools/pgo_merge.py and tools/pgo_summary.py, from sa2-nx).

  python3 port/switch/tools/pgo_merge.py <stream> [<stream> ...] [--newer <stream> [<stream> ...]] [--out <profile folder>]

The streams name the .gcda files with the profile folder the instrumented build was configured with (RESOT_PGO_DIR):
merge on this Mac. merge-stream ADDS to .gcda files already there, so this stops when the folder already has some
(move them aside first). All streams before --newer must come from the SAME instrumented build.
--newer: streams of a later instrumented build (the same one for all of them), whose code the profile is for. A function
keeps the counts of the first streams where both builds have it with the same shape (GCC's own test: the checksum of its
control flow graph) and takes the newer ones' where it changed or is new, so a long recording outlives small edits.
"""
import os
import struct
import subprocess
import sys
import tempfile

TOOL = '/opt/devkitpro/devkitA64/bin/aarch64-none-elf-gcov-tool'
TAG_SUMMARY = 0xA1000000
TAG_ARCS = 0x01A10000
TAG_FUNCTION = 0x01000000
MAGIC = 0x67636461  # 'gcda'


def records(data):
    if len(data) < 16 or struct.unpack_from('<I', data, 0)[0] != MAGIC:
        raise ValueError('not a little-endian gcda file')
    pos = 16
    while pos + 8 <= len(data):
        tag, length = struct.unpack_from('<Ii', data, pos)
        if length < 0:  # counters that are all zero: their count, negated, and no data
            yield tag, pos + 8, 0
            pos += 8
            continue
        yield tag, pos + 8, length
        pos += 8 + length


def fill_summary(folder, sessions):
    files = [os.path.join(d, f) for d, _, fs in os.walk(folder) for f in fs if f.endswith('.gcda')]
    top = 0
    for path in files:
        data = open(path, 'rb').read()
        for tag, start, length in records(data):
            if tag == TAG_ARCS:
                for i in range(length // 8):
                    top = max(top, struct.unpack_from('<Q', data, start + 8 * i)[0])
    sum_max = min(top, 0xFFFFFFFF)
    patched = 0
    for path in files:
        data = bytearray(open(path, 'rb').read())
        for tag, start, length in records(data):
            if tag == TAG_SUMMARY and length >= 8:
                struct.pack_into('<II', data, start, sessions, sum_max)
                patched += 1
                break
        open(path, 'wb').write(data)
    print('summary: runs=%d sum_max=%d in %d of %d files' % (sessions, sum_max, patched, len(files)))


def functions(data):
    """The file's head and { ident: [shape, bytes of its records] } in order."""
    head, out, ident, begin = len(data), {}, None, 0
    pos = 16
    while pos + 8 <= len(data):
        tag, length = struct.unpack_from('<Ii', data, pos)
        end = pos + 8 + max(length, 0)
        if tag == TAG_FUNCTION or tag == 0:
            if ident is not None:
                out[ident][1] = data[begin:pos]
            ident = None
            head = min(head, pos)
            if tag == TAG_FUNCTION and length >= 12:
                ident, _, shape = struct.unpack_from('<III', data, pos + 8)
                out[ident] = [shape, b'']
                begin = pos
            elif tag == 0:
                return data[:head], out, data[pos:]
        pos = end
    if ident is not None:
        out[ident][1] = data[begin:pos]
    return data[:head], out, data[pos:]


def arcs(rec):
    """The largest count among a function's own arcs."""
    pos, top = 0, 0
    while pos + 8 <= len(rec):
        tag, length = struct.unpack_from('<Ii', rec, pos)
        if tag == TAG_ARCS and length > 0:
            top = max(top, max(struct.unpack_from('<%dQ' % (length // 8), rec, pos + 8)))
        pos += 8 + max(length, 0)
    return top


def combine(old, new, out):
    kept = changed = fresh = busy = 0
    names = []
    for d, _, fs in os.walk(new):
        for f in fs:
            if not f.endswith('.gcda'):
                continue
            path = os.path.join(d, f)
            rel = os.path.relpath(path, new)
            head, b, tail = functions(open(path, 'rb').read())
            before = os.path.join(old, rel)
            a = functions(open(before, 'rb').read())[1] if os.path.exists(before) else {}
            parts = [head]
            for ident, (shape, rec) in b.items():
                if ident in a and a[ident][0] == shape:
                    parts.append(a[ident][1])
                    kept += 1
                    continue
                parts.append(rec)
                changed, fresh = changed + (ident in a), fresh + (ident not in a)
                names.append((arcs(rec), '%s %08x' % (rel, ident)))
            to = os.path.join(out, rel)
            os.makedirs(os.path.dirname(to), exist_ok=True)
            open(to, 'wb').write(b''.join(parts) + tail)
    print('combined: %d functions keep the older counts, %d changed and %d new ones take the newer' % (kept, changed, fresh))
    for n, w in sorted(names, reverse=True)[:12]:
        print('  %14d  %s' % (n, w))


def main():
    args = sys.argv[1:]
    newer = []
    if '--newer' in args:
        i = args.index('--newer')
        j = next((k for k in range(i + 1, len(args)) if args[k].startswith('--')), len(args))
        newer = args[i + 1:j]
        del args[i:j]
    root = os.path.dirname(os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))))
    out = os.path.join(root, 'pgo')
    if '--out' in args:
        i = args.index('--out')
        out = os.path.abspath(args[i + 1])
        del args[i:i + 2]
    if not args:
        sys.exit(__doc__)
    os.makedirs(out, exist_ok=True)
    if any(f.endswith('.gcda') for _, _, fs in os.walk(out) for f in fs):
        sys.exit(out + ' already has .gcda files: move them aside first (merge-stream would add to them)')
    for path in args + newer:
        # merge-stream writes to the folder named in the stream, whatever --out says (25 Dec 2026: a trial run with
        # --out added to the profile in use)
        if (out + os.sep).encode() not in open(path, 'rb').read():
            sys.exit('%s names another profile folder than %s: nothing merged' % (path, out))
    def merge(streams):
        for path in streams:
            print('merging %s (%.1f MB)' % (path, os.path.getsize(path) / 1048576.0), flush=True)
            if subprocess.run([TOOL, 'merge-stream', path]).returncode:
                sys.exit('gcov-tool merge-stream failed on ' + path)

    merge(args)
    if newer:
        with tempfile.TemporaryDirectory(dir=os.path.dirname(out)) as t:
            os.rename(out, os.path.join(t, 'old'))
            os.makedirs(out)
            merge(newer)
            os.rename(out, os.path.join(t, 'new'))
            os.makedirs(out)
            combine(os.path.join(t, 'old'), os.path.join(t, 'new'), out)
    count = sum(1 for _, _, fs in os.walk(out) for f in fs if f.endswith('.gcda'))
    if not count:
        sys.exit('no .gcda file in %s after merging: the streams name another folder' % out)
    fill_summary(out, len(args))
    print('%d session(s) merged into %d file(s) in %s' % (len(args), count, out))


if __name__ == '__main__':
    main()
