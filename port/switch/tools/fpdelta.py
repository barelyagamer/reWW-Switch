"""reWW: each lifted function's x87 stack depth change (tools/fp_static.py
body_delta), for fp_static.translate_cfg's calls. Usage:
    fpdelta.py <gen dir> <out.txt> [native replacements...]
Functions are solved callee first; a call to an unsolved function (indirect,
recursive, unknown) leaves the caller unsolved. A host routine replacing a
lifted one is trusted only when its body leaves the depth unchanged.
"""
import os
import re
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import fp_static as fs  # noqa: E402
from localize_regs import hoist_comments  # noqa: E402  (the same text localize_regs.py works on)


def open_if_changed(path):
    """Like open(path, "w"), but the file keeps its time when its contents stay the same: the build then skips what depends on it."""
    import io
    class F(io.StringIO):
        def close(self):
            if not self.closed:
                new = self.getvalue()
                try:
                    with open(path) as f:
                        same = f.read() == new
                except OSError:
                    same = False
                if not same:
                    with open(path, "w") as f:
                        f.write(new)
            super().close()
        def __exit__(self, *a):
            self.close()
    return F()


FUNC = re.compile(r"^void (sub_[0-9A-Fa-f]+)(_gen)?\(void\)\s*$")


def main():
    gen, out_path = sys.argv[1], sys.argv[2]
    host = set(sys.argv[3:])             # native replacements: trusted only for no change
    bodies = {}
    for root, _, files in os.walk(gen):
        for f in sorted(files):
            if not f.endswith(".c") or f.startswith("recomp_"):
                continue
            lines = open(os.path.join(root, f), encoding="utf-8", errors="surrogateescape").read().split("\n")
            i = 0
            while i < len(lines):
                m = FUNC.match(lines[i])
                if not m or i + 1 >= len(lines) or lines[i + 1].strip() != "{":
                    i += 1
                    continue
                j = i + 2
                while j < len(lines) and lines[j] != "}":
                    j += 1
                bodies[m.group(1)] = [hoist_comments(l) for l in lines[i + 2:j]]
                i = j + 1
    deltas = {}
    known = os.path.join(gen, os.pardir, "fp_depths.txt")   # measured ones (C library)
    if os.path.exists(known):
        for l in open(known):
            p = l.split("#", 1)[0].split()
            if len(p) == 2:
                deltas[p[0]] = int(p[1])
    for _ in range(40):
        new = 0
        for n, body in bodies.items():
            if n in deltas:
                continue
            dl = fs.body_delta(body, deltas)
            if dl is not None:
                deltas[n] = dl
                new += 1
        if not new:
            break
    for n in host:
        if deltas.get(n, 0) != 0:
            del deltas[n]
    with open_if_changed(out_path) as o:
        for n in sorted(deltas):
            o.write("%s %d\n" % (n, deltas[n]))
    nz = sum(1 for v in deltas.values() if v)
    sys.stderr.write("fpdelta: %d functions, %d solved (%d change the depth)\n" % (len(bodies), len(deltas), nz))


if __name__ == "__main__":
    main()
