#!/usr/bin/env python3
"""reWW: builds src/combiner_list.c, the surface programs prepared before the game starts.

  python3 tools/make_combiner_list.py [more combiners.txt ...]

data/combiners.txt  keys met while playing ("c1" and 41 hex words: register-combiner settings, numbers
                    only; the program is generated from our own template). Given files are merged into it.
gen/psdefs.txt      the settings of every effect the game can create, met or not: 36 words (8 stages of
                    colour in, alpha in, colour out, alpha out; control; texture modes; final 0 and 1).
                    Read out of the translated game code, so like that code it stays in source/*/gen and is
                    never committed or shared; with it the full list is written to gen/combiner_list_full.inc,
                    which the build prefers. Without it src/combiner_list.c (keys met only) is used.

A key is canonical when no bit in it is without effect (resot_ps_canonical, resot_native_combiner.h: canon()
below is the same rule). Around each effect this adds what Direct3D and the renderer vary: fog and specular in
the final combiner, the alpha test, texture borders, render targets read in place, and the blur's tap weights;
and the fixed-function single-stage programs."""
import os, sys
here = os.path.dirname(os.path.abspath(__file__))
D = os.path.join(here, '..', 'data')
out = os.path.join(here, '..', 'src', 'combiner_list.c')
G = os.environ.get('RESOT_GEN', os.path.join(here, '..', '..', '..', 'source', 'xbox-retail', 'gen'))
full = os.path.join(G, 'combiner_list_full.inc')

def seeded(k, n):
    """does anything read R0's alpha (stage 0's texture alpha at first) before a stage writes it?"""
    for s in range(n):
        i, a, oc, oa = k[s * 4:s * 4 + 4]
        if any(((w >> sh) & 15) == 12 for w in (i, a) for sh in (0, 8, 16, 24)) or ((oc >> 12) | (oa >> 12)) & 4: return True
        if 12 in (oa & 15, (oa >> 4) & 15, (oa >> 8) & 15): return False
    return True

DEP = (6, 15, 16)  # texture modes that read the stage before (resot_ps_dependent)
def table(s, m): return s == 3 and m == 9  # a table looked up with two dot products (resot_ps_dot_table)

def canon(k):
    k = list(k); n = min(k[32] & 255, 8); sp = k[33]
    for i in range(n * 4, 32): k[i] = 0
    if not k[36]: k[37] = 0
    if all(((sp >> (s * 5)) & 31) != 5 for s in range(4)): k[38] = 0
    if not k[39]:
        for i in list(range(32)) + [32, 34, 35]: k[i] = 0
        read = 1
    else:
        words = [k[s * 4 + j] for s in range(n) for j in (0, 1)]
        if k[34] or k[35]: words += [k[34], k[35] & 0xFFFFFF00]
        read = 0
        for w in words:
            for sh in (0, 8, 16, 24):
                if ((w >> sh) & 12) == 8: read |= 1 << ((w >> sh) & 3)
        if sp & 31 and not read & 1 and seeded(k, n): read |= 1
    if k[39]:
        if (read >> 3) & 1 and table(3, (sp >> 15) & 31): read |= 2
        for s in (3, 2, 1):
            if (read >> s) & 1 and (sp >> (s * 5)) & 31 in DEP: read |= 1 << (s - 1)
    keep = 0
    for s in range(4):
        m = (sp >> (s * 5)) & 31
        if not (read >> s) & 1:
            if m != 5: sp &= ~(31 << (s * 5))
        elif not k[39] or 1 <= m <= 3 or s and m in DEP:
            keep |= (0x4000001 if (k[40] >> (26 + s)) & 1 else 0x111111) << s  # RESOT_PS_DEPTHCMP: a shadow map has no border
            if 1 <= m <= 3: sp = sp & ~(31 << (s * 5)) | 1 << (s * 5)
        elif table(s, m): keep |= 0x101 << s
    if n == 1 and not ((k[2] | k[3]) >> 12) & 4: k[32] &= 255  # one stage that does not choose by a bit
    k[33] = sp; k[40] &= keep
    return tuple(k)

def load(path):
    keys = set()
    if os.path.exists(path):
        for line in open(path, errors='replace'):
            p = line.split()
            if len(p) == 42 and p[0] == 'c1':
                try: k = tuple(int(w, 16) for w in p[1:])
                except ValueError: continue
                # keys written before the dependent modes and the table were drawn lack their textures
                modes = [(k[33] >> (s * 5)) & 31 for s in range(4)]
                if all(m not in DEP and not table(s, m) or (k[40] >> s) & 1 for s, m in enumerate(modes)): keys.add(k)
    return keys

def expand(base, program, f0, f1):
    """the effect, and the effect with one of its textures missing (Direct3D turns that stage off)"""
    if (base[0] & 0x00FF00FF) == 0x00C800C9 and (base[1] & 0x00FF00FF) == 0x00D800D9:  # the blur: never fogged or tested
        k = list(base) + [program, f0 or 0x0000000C, f1 or 0x1C80, 0, 0, 0, 1, 0]
        used = canon(k[:40] + [0xF])[40] & 15
        for b in range(used + 1):
            for c in (range(used + 1) if b == used else (0, used)):
                yield canon(k[:40] + [used | b << 16 | c << 20])
        return
    yield from variants(base, program, f0, f1, False)
    for s in range(4):
        if 1 <= (program >> (s * 5)) & 31 <= 3:
            yield from variants(base, program & ~(31 << (s * 5)), f0, f1, True)

def variants(base, program, f0, f1, few, map_at=0):
    """base: 32 combiner words + control; map_at: stages (bits) that hold a shadow map read as an ordinary picture (mode 1)"""
    k = list(base) + [program, f0, f1 or 0x1C80, 0, 0, 0, 1, 0]
    used = canon(k[:40] + [0xF])[40] & 15               # stages whose texture reaches a pixel
    shadow = sum(1 << (26 + s) for s in range(4) if (used >> s) & 1 and ((program >> (s * 5)) & 31 == 2 or (map_at >> s) & 1))  # mode 2: a shadow map
    stages = [s for s in range(4) if (used >> s) & 1]
    finals = [f0] if f0 else [0x0000000C, 0x130C0300, 0x0000000E, 0x130E0300]
    if f0 in (0x0000000C, 0x130C0300): finals = [0x0000000C, 0x130C0300]
    if f0 in (0x0000000E, 0x130E0300): finals = [0x0000000C, 0x130C0300, 0x0000000E, 0x130E0300]
    subsets = [0]
    for s in stages: subsets += [b | 1 << s for b in subsets]
    borders = [0] if few else subsets if len(stages) <= 3 else [0, used]
    for f in finals:
        for test in (0, 0x204):
            for b in borders:
                yield canon(k[:34] + [f, k[35], int(test != 0), test, 0, 1, used | b << 16 | shadow])
    if few or shadow: return
    plain = f0 or 0x0000000C
    for b in borders:                                    # screen effects: no fog, no alpha test
        for r in (subsets if len(stages) <= 3 else [0, used]):
            if r and b in (0, r, used): yield canon(k[:34] + [plain, k[35], 0, 0, 0, 1, used | b << 16 | r << 20])

seen = load(os.path.join(D, 'combiners.txt'))
for path in sys.argv[1:]: seen |= load(path)
seen = {canon(k) for k in seen}
with open(os.path.join(D, 'combiners.txt'), 'w') as f:
    for k in sorted(seen): f.write('c1 ' + ' '.join('%08x' % w for w in k) + '\n')

def write(path, order, met, origin):
    with open(path, 'w') as f:
        f.write('/* Generated by tools/make_combiner_list.py from %s. Do not edit. */\n' % origin)
        f.write('#include <stdint.h>\n')
        f.write('const unsigned resot_builtin_combiner_count = %d;\n' % len(order))
        f.write('const unsigned resot_builtin_combiner_met = %d; /* the first ones: met while playing */\n' % met)
        f.write('const uint32_t resot_builtin_combiners[][41] = {\n')
        for k in order: f.write('    {' + ','.join('0x%x' % w for w in k) + '},\n')
        f.write('};\n')

write(out, sorted(seen), len(seen), 'data/combiners.txt')
if not os.path.exists(os.path.join(G, 'psdefs.txt')): sys.exit('%d programs (keys met only)' % len(seen))
defs = set()
for line in open(os.path.join(G, 'psdefs.txt')):
    p = line.split()
    if len(p) >= 36: defs.add(tuple(int(w, 16) for w in p[:36]))
for k in seen: defs.add(tuple(k[:36]))
# The camera blur: stages 0 and 1 hold one weight register per tap (c0 or c1, plus or minus), 1-4 taps.
for d in list(defs):
    if d[0] != 0xC1C8C2C9: continue
    for taps in (1, 2, 3, 4):
        for signs in range(1 << taps):
            w = [((0xE0 if (signs >> t) & 1 else 0xC0) | (1 + (t & 1))) if t < taps else 0 for t in range(4)]
            e = list(d)
            e[0] = w[0] << 24 | 0xC80000 | w[1] << 8 | 0xC9; e[1] = (w[0] << 24 | w[1] << 8) | 0x10D810D9
            e[4] = w[2] << 24 | 0xCA0000 | w[3] << 8 | 0xCB; e[5] = (w[2] << 24 | w[3] << 8) | 0x10DA10DB
            e[33] = d[33] & ((1 << (5 * taps)) - 1)
            defs.add(tuple(e))
# Direct3D's fixed-function single stage: one colour and one alpha operation, x1 or x2.
for c in (0x08200000, 0x08040000, 0x08010000, 0x04200000, 0x04010000, 0x01200000):
    for a in (0x18200000, 0x18140000, 0x18110000, 0x14200000, 0x14110000, 0x11200000):
        for oc in (0x00000C00, 0x00010C00):
            defs.add(tuple([c, a, oc, 0xC00] + [0] * 28 + [1, 1, 0x0000000C, 0x1C80]))
keys = set(seen)
for d in defs: keys.update(expand(d[:33], d[33], d[34], d[35]))
# Warrior Within: surfaces that receive a figure's shadow (made by 0x000C9260) multiply stage 1 into the light: there it is a shadow map in mode 1.
for d in defs:
    if d[33] == 0x1021 and d[1] in (0x1139CA31, 0x1239CA32): keys.update(variants(d[:33], d[33], d[34], d[35], False, 2))
    if d[33] == 0x20421 and d[1] == 0x1139CB31: [keys.update(variants(d[:33], d[33], d[34], d[35], False, m)) for m in (2, 4, 6)]    # one or two figures: stages 1 and 2
order = sorted(seen) + sorted(keys - seen)               # the ones known to be drawn first
write(full, order, len(seen), 'data/combiners.txt and psdefs.txt')
print('%d met, %d effects -> %d programs' % (len(seen), len(defs), len(order)))
