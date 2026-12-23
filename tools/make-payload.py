#!/usr/bin/env python3
"""Fill payload/ for the installer: the WarriorWithin.nro build and the compiled surface
shaders, plus manifest.json (path, size, SHA-256 of each file).

  python3 tools/make-payload.py --nro <the .nro build> --fresh <shadercache dir> --version <v>

--fresh is the shadercache of ONE run of that same build which started with an empty
folder: its .dksh files are then the renderer's own few programs only.

Never packed: compiled vertex programs of the game (vertex records of shaders.pack,
src1-v-*, vertex.txt). They are made from the game's own shaders.bin; every player's
Switch prepares them from their own copy at the first start.
"""
import argparse, hashlib, json, os, shutil, struct, sys

ap = argparse.ArgumentParser()
ap.add_argument('--nro', required=True)
ap.add_argument('--fresh', required=True)
ap.add_argument('--version', required=True)
ap.add_argument('--out', default=os.path.join(os.path.dirname(__file__), '..', 'payload'))
a = ap.parse_args()

MAGIC = b'RSPACK1\0'
def surface_records(path):
    """The surface (fragment) records of a shaders.pack, as sdl_gpu_deko3d.cpp writes them."""
    data = open(path, 'rb').read()
    if data[:8] != MAGIC: sys.exit('not a shader pack: ' + path)
    at, out, vertex = 8, {}, 0
    while at + 24 <= len(data):
        key, v, size, total, zero = struct.unpack_from('<QIIII', data, at)
        body = data[at + 24:at + 24 + size]
        h = 2166136261
        for byte in body: h = ((h ^ byte) * 16777619) & 0xFFFFFFFF
        if v > 1 or zero or len(body) != size or h != total: break
        if v: vertex += 1
        else: out[key] = data[at:at + 24 + size]
        at += 24 + size
    if at != len(data): sys.exit('%s: damaged at byte %d' % (path, at))
    return out, vertex

records, left_out = surface_records(os.path.join(a.fresh, 'shaders.pack'))
own = sorted(n for n in os.listdir(a.fresh) if n.endswith('.dksh'))
if len(own) > 12: sys.exit('%d .dksh files: not the folder of one fresh run' % len(own))

out = os.path.abspath(a.out)
if os.path.isdir(out):
    shutil.rmtree(out)
os.makedirs(os.path.join(out, 'shadercache'))
# The only .nro in switch/reWW, so the Homebrew Menu shows the folder as the game (with the title in the NRO,
# "Warrior Within"). No space in the name: a Sphaira forwarder quotes such a path and then cannot open it (2002-6005).
NRO = 'WarriorWithin.nro'
shutil.copyfile(a.nro, os.path.join(out, NRO))
for name in own: shutil.copyfile(os.path.join(a.fresh, name), os.path.join(out, 'shadercache', name))
with open(os.path.join(out, 'shadercache', 'shaders.pack'), 'wb') as f:
    f.write(MAGIC)
    for key in sorted(records): f.write(records[key])

files = []
for root, _, names in os.walk(out):
    for name in sorted(names):
        if name == 'manifest.json':
            continue
        p = os.path.join(root, name)
        rel = os.path.relpath(p, out).replace(os.sep, '/')
        data = open(p, 'rb').read()
        files.append({'path': rel, 'size': len(data), 'sha256': hashlib.sha256(data).hexdigest()})
files.sort(key=lambda f: (f['path'] != NRO, f['path']))
json.dump({'version': a.version, 'files': files}, open(os.path.join(out, 'manifest.json'), 'w'), indent=1)
print(f"payload: {len(files)} files, {sum(f['size'] for f in files) / 1048576:.1f} MB, {len(records)} surface programs, "
      f"{len(own)} of the renderer's own; left out {left_out} vertex programs of the game")
