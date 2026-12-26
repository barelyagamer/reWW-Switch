"""Which guest registers each lifted function can touch, callees included.

    python callsum.py <gen dir> <out.txt> [renamed function ...]

reWW (console run 8 profile): localize_regs.py keeps a function's registers in
locals and writes them all back to the thread-locals before every call and
reads them all again after it (RL_OUT/RL_IN), ~25-40 instructions a call,
because one file cannot see what the callee uses. This pass reads every lifted
function, collects the registers it names (localize_regs.reg_usage) and its
direct callees, and closes over the call graph. A call to a function whose
whole call tree touches only some registers then only needs those synced
(localize_regs.py --call-summary).

A function's set is "all" when it makes an indirect call or tail jump, calls a
function this pass cannot see (host code, a kernel thunk), or is a hook target:
a name defined in gen/ only as sub_X_gen (the host defines sub_X) or listed on
the command line (CMake's RESOT_HLE_RENAMES). Output: one line per function
with a smaller set, "sub_X reg,reg,...". The generated sources are only read.
"""
import os
import re
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import localize_regs as lr  # noqa: E402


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
DIRECT = re.compile(r"RECOMP_ABI_CALL\(\s*0x[0-9A-Fa-f]+u?\s*,\s*(sub_[0-9A-Fa-f]+)\s*\)")
PLAIN_CALL = re.compile(r"\b(sub_[0-9A-Fa-f]+)\(\);")
OPAQUE = re.compile(r"\bRECOMP_I(?:CALL|TAIL)|\bRECOMP_DISPATCH|\bsetjmp\b|\blongjmp\b")
ALL = frozenset(lr.REGS)
XMMS = frozenset("xmm%d" % k for k in range(8))
# x87 state: the stack, its top, the status and control words.
FP_ANY = re.compile(r"\bfp_[a-z0-9_]+\(|\bg_fp_|\bRECOMP_F|\brecomp_(?:fist|frndint|load80|store80|fxam)\b")
FULL = ALL | XMMS | {"fp"}


def main():
    gen, out_path = sys.argv[1], sys.argv[2]
    # "sub_X": a renamed guest routine the host replaces (all registers).
    # "sub_X+r,r,..": the host routine runs either its gen body or a fast path
    # that touches only the listed registers (xmmN, fp allowed): its gen body's
    # set plus those.
    renamed, hook_extra = set(), {}
    for a in sys.argv[3:]:
        if "+" in a:
            n, extra = a.split("+", 1)
            hook_extra[n] = set(extra.split(","))
        else:
            renamed.add(a)
    named, callees, opaque, gen_suffix = {}, {}, set(), set()
    for root, _, files in os.walk(gen):
        for f in sorted(files):
            if not f.endswith(".c"):
                continue
            lines = open(os.path.join(root, f), encoding="utf-8", errors="surrogateescape").read().split("\n")
            i = 0
            while i < len(lines):
                m = FUNC.match(lines[i])
                if not m:
                    i += 1
                    continue
                name, suffix = m.group(1), m.group(2)
                j = i + 1
                while j < len(lines) and lines[j] != "}":
                    j += 1
                body = lines[i + 1:j]
                i = j + 1
                if suffix:
                    gen_suffix.add(name)   # the host defines sub_X: a hook
                    continue
                code = "\n".join(re.sub(r"/\*.*?\*/", " ", l).partition("/*")[0] for l in body)
                regs, _ = lr.reg_usage(body)
                named[name] = set(regs) | {"esp"} | {"xmm" + k for k in lr.XMM_USE.findall(code)}
                if FP_ANY.search(code):
                    named[name].add("fp")
                callees[name] = set(DIRECT.findall(code)) | set(PLAIN_CALL.findall(code))
                if OPAQUE.search(code):
                    opaque.add(name)
    known = {n for n in named if n not in gen_suffix and n not in renamed}
    touched = {}
    for n in named:
        if n not in known or n in opaque or any(c not in known for c in callees[n]):
            touched[n] = set(FULL)
        else:
            touched[n] = set(named[n])
    for n, extra in hook_extra.items():
        if n in touched:
            touched[n] |= extra
    changed = True
    while changed:                       # close over the call graph
        changed = False
        for n in known:
            t = touched[n]
            if len(t) == len(FULL):
                continue
            for c in callees[n]:
                extra = touched[c] - t
                if extra:
                    t |= extra
                    changed = True
    small = sorted(n for n in known if len(touched[n]) < len(FULL))
    with open_if_changed(out_path) as o:
        for n in small:
            t = touched[n]
            o.write("%s %s xmm=%s fp=%d\n" % (n, ",".join(r for r in lr.REGS if r in t),
                    ",".join(str(k) for k in range(8) if "xmm%d" % k in t) or "-", "fp" in t))
    sys.stderr.write("callsum: %d functions, %d with fewer than all registers\n" % (len(named), len(small)))


if __name__ == "__main__":
    main()
