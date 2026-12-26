"""Which xmm registers are still needed at each call and return (whole program).

    python xmmlive.py <out.txt> --gen <gen dir> --host <c file or dir> ... --xbe <default.xbe>

reWW (ship fight, console run 18): a lifted function that keeps xmm registers in
locals wrote every one of them back to the thread-locals at each return and around
each call, because one file cannot see whether anybody reads them afterwards
(up to 7% of the title thread with the address arithmetic). This pass computes, per
32-bit lane, for every lifted function:
    use   lanes it (or a callee) may read before writing them
    mod   registers it (or a callee) may write
    must  lanes written on every path from entry to return
    out   lanes some caller may read after it returns
localize_regs.py (--xmm-live) then drops a store whose value nobody can read.
Every approximation errs on the side of keeping a value: an unknown statement reads
all it names, an indirect call may reach any function whose address occurs in the
XBE or as a constant in the code, hand-written host routines (target_hooks.c,
direct_hooks.c, ...) may call, in any order and any number of times, every function
they name. Output: "sub_X use mod must out" (hex lane masks, 4 bits per register),
then "@icall use mod must out" for indirect calls. The sources are only read.
"""
import bisect
import os
import re
import struct
import sys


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
XMM = re.compile(r"\bxmm([0-7])\b")
LABEL = re.compile(r"^(loc_[0-9A-Fa-f]+): ?;")
GOTO = re.compile(r"\bgoto (loc_[0-9A-Fa-f]+);")
DIRECT = re.compile(r"(?:RECOMP_ABI_CALL\(\s*0x[0-9A-Fa-f]+u?\s*,\s*|RLCALL\()(sub_[0-9A-Fa-f]+)(_gen)?\s*[,)]")
PLAIN_CALL = re.compile(r"\b(sub_[0-9A-Fa-f]+)(_gen)?\(\);")
ICALL = re.compile(r"\bRECOMP_ICALL")
ITAIL = re.compile(r"\bRECOMP_ITAIL|\bRECOMP_DISPATCH")
SETJMP = re.compile(r"\b(?:setjmp|longjmp)\b")
RETURN = re.compile(r"\breturn\s*;")
ALL = 0xFFFFFFFF
IND = "@icall"
ANY = "@any"                            # may be any code at all: needs and keeps everything
ITAIL_ARG = re.compile(r"\bRECOMP_ITAIL\((.*)\);\s*return")
JT = re.compile(r"_jt = MEM32\(.*?\+ 0x([0-9A-Fa-f]+)\)")
JT_N = re.compile(r"/\* switch: (\d+) entries")
JT_CASE = re.compile(r"_jt == 0x([0-9A-Fa-f]+)u\) goto")
XBE = None
# Words equal to sub_00050800's address that are numbers: one entry of a falling sequence
# of table values (.rdata 0x57A3C0: 60085, 4F0B9, 36728, 1BC1C, ...), and an unaligned hit.
NOT_POINTERS = (0x0057A400, 0x00593C47)


class Xbe:
    def __init__(self, path):
        self.d = d = open(path, "rb").read()
        base, n, sh = (struct.unpack_from("<I", d, o)[0] for o in (0x104, 0x11C, 0x120))
        self.secs = []
        for i in range(n):
            fl, va, vs, raw, rs, nm = struct.unpack_from("<6I", d, sh - base + i * 56)
            self.secs.append((va, min(vs, rs) if vs else rs, raw))

    def data_words(self):
        """Every 4-byte value at any offset outside the first section (.text)."""
        s = set()
        for v, n, raw in self.secs[1:]:
            b = bytearray(self.d[raw:raw + n])
            for a in NOT_POINTERS:
                if v <= a and a + 4 <= v + n:
                    b[a - v:a - v + 4] = bytes(4)
            for off in range(4):
                m = (len(b) - off) // 4
                s.update(struct.unpack_from("<%dI" % m, b, off))
        return s

    def starts_function(self, va):
        """16-aligned and right after padding or a return."""
        for v, n, raw in self.secs:
            if v < va < v + n:
                p = self.d[raw + va - v - 3:raw + va - v]
                return va % 16 == 0 and (p[2] in (0xCC, 0x90, 0xC3) or (p[0] == 0xC2 and p[2] == 0))
            if va == v:
                return True
        return False

    def word(self, va):
        for v, n, raw in self.secs:
            if v <= va and va + 4 <= v + n:
                return struct.unpack_from("<I", self.d, raw + va - v)[0]
        return None


def covered_switches(lines):
    """Line numbers of `RECOMP_ITAIL(_jt)` fallbacks that cannot run: every entry of the
    switch's table (read from the XBE) has its own goto."""
    good = set()
    k = 0
    while k < len(lines):
        m = JT.search(lines[k])
        if m:
            table, n, cases, e = int(m.group(1), 16), JT_N.search(lines[k]), set(), k + 1
            while e < len(lines) and "RECOMP_ITAIL(_jt)" not in lines[e]:
                cases.update(int(x, 16) for x in JT_CASE.findall(lines[e]))
                e += 1
            if n and XBE and e < len(lines) and all(XBE.word(table + 4 * q) in cases for q in range(int(n.group(1)))):
                good.add(e)
            k = e
        k += 1
    return good
X = r"xmm([0-7])"


def low(k): return 1 << (4 * k)
def high(k): return 0xC << (4 * k)
def lo2(k): return 0x3 << (4 * k)
def full(k): return 0xF << (4 * k)


def strip(line):
    line = re.sub(r"/\*.*?\*/", " ", line)
    return line.partition("/*")[0].partition("//")[0]


def expr_use(e):
    """Lanes an expression reads: xmmN.f[0] the low one, anything else all four."""
    u = 0
    e2 = re.sub(X + r"\.f\[0\]", lambda m: "@%s@" % m.group(1), e)
    for m in re.finditer(r"@([0-7])@", e2):
        u |= low(int(m.group(1)))
    for m in XMM.finditer(e2):
        u |= full(int(m.group(1)))
    return u


SIMPLE = re.compile(r"^(?:[^{}]*;)\s*$")


REG = re.compile(r"^\s*" + X + r"\s*$")
CALLEXPR = re.compile(r"^\s*(XMM_\w+)\((.*)\)\s*$", re.S)
LANEWISE = {"XMM_ADD", "XMM_SUB", "XMM_MUL", "XMM_DIV", "XMM_MIN", "XMM_MAX", "XMM_XOR", "XMM_AND", "XMM_OR", "XMM_ANDN"}
# Source lanes of each result lane: (argument, lane).
PICK = {
    "XMM_UNPACK_LOW": ((0, 0), (1, 0), (0, 1), (1, 1)),
    "XMM_UNPACK_HIGH": ((0, 2), (1, 2), (0, 3), (1, 3)),
    "XMM_MOVE_LOW_TO_HIGH": ((0, 0), (0, 1), (1, 0), (1, 1)),
    "XMM_MOVE_HIGH_TO_LOW": ((1, 2), (1, 3), (0, 2), (0, 3)),
}


def split_args(s):
    out, d, cur = [], 0, ""
    for ch in s:
        if ch == "," and d == 0:
            out.append(cur)
            cur = ""
            continue
        d += {"(": 1, ")": -1}.get(ch, 0)
        cur += ch
    return out + [cur]


def stmt_op(s):
    """One plain statement as (defined lanes, lanes read whatever happens,
    ((result lane bit, source lane bit), ...)): the last reads only matter when
    the result lane is needed afterwards (the operation has no other effect)."""
    s = s.strip()
    m = re.match(r"^" + X + r"\s*=(?!=)(.*)$", s, re.S)
    if m:
        k, e = int(m.group(1)), m.group(2)
        lane = lambda r, l: 1 << (4 * r + l)
        r = REG.match(e)
        if r:
            return full(k), 0, tuple((lane(k, l), lane(int(r.group(1)), l)) for l in range(4))
        c = CALLEXPR.match(e)
        if c:
            name, args = c.group(1), split_args(c.group(2))
            regs = [int(REG.match(a).group(1)) if REG.match(a) else None for a in args]
            plain = all(x is not None or not XMM.search(a) for x, a in zip(regs, args))
            if name in LANEWISE and plain and len(args) == 2:
                if name == "XMM_XOR" and regs[0] is not None and regs[0] == regs[1]:
                    return full(k), 0, ()
                return full(k), 0, tuple((lane(k, l), lane(q, l)) for q in regs if q is not None for l in range(4))
            if name in PICK and len(args) == 2 and None not in regs:
                return full(k), 0, tuple((lane(k, l), lane(regs[a], sl)) for l, (a, sl) in enumerate(PICK[name]))
            if name == "XMM_SHUFFLE" and len(args) == 3 and None not in regs[:2] and \
                    re.match(r"^\s*(0x[0-9A-Fa-f]+|\d+)u?\s*$", args[2]):
                im = int(args[2].strip().rstrip("u"), 0)
                return full(k), 0, tuple((lane(k, l), lane(regs[l >> 1], (im >> (2 * l)) & 3)) for l in range(4))
        u = expr_use(e)                 # XMM_ZERO, XMM_SCALAR(MEMF(..)), XMM_MEM: reads none
        return full(k), u, ()
    m = re.match(r"^" + X + r"\.f\[0\]\s*=(?!=)(.*)$", s, re.S)
    if m:
        k, e = int(m.group(1)), m.group(2)
        u = expr_use(e)
        if re.search(r"\b(?!sqrtf\b|MEMF\b|S?MEM32\b|float\b|int32_t\b)[A-Za-z_]\w*\s*\(", e):
            return low(k), u, ()        # a call to something else: keep its inputs
        return low(k), 0, tuple((low(k), 1 << b) for b in range(32) if u >> b & 1)
    m = re.match(r"^XMM_LOAD_(LOW|HIGH)\(\s*" + X + r"\s*,([^;]*)\)$", s)
    if m and not XMM.search(m.group(3)):
        k = int(m.group(2))
        return (high(k) if m.group(1) == "HIGH" else lo2(k)), 0, ()
    m = re.match(r"^XMM_STORE_(LOW|HIGH)\(([^;]*),\s*" + X + r"\s*\)$", s)
    if m and not XMM.search(m.group(2)):
        k = int(m.group(3))
        return 0, (high(k) if m.group(1) == "HIGH" else lo2(k)), ()
    return 0, expr_use(s), ()


def line_ops(code):
    """A source line's statements, last first; calls and jumps aside."""
    if "xmm" not in code:
        return ()
    if re.search(r"[{}]|\b(?:if|else|for|while|do|switch|case|goto|return)\b|&\s*\(?\s*xmm", code):
        return ((0, sum_full(code), ()),)
    return tuple(stmt_op(s) for s in reversed(code.split(";")) if "xmm" in s)


# A live set has two halves: the low 32 bits are lanes that are read, the high 32 bits
# (TOKEN) lanes needed only because a caller may read them after this function returns.
# Reaching the entry unwritten, the second kind is a value passing through untouched,
# not something this function reads; once an operation computes a needed result from a
# lane, that lane is read for real, whichever kind the result was.
TOKEN = 32


def fold(o):
    return (o | o >> TOKEN) & ALL


def back(ops, o):
    for d, u, pairs in ops:
        v = (o & ~(d | d << TOKEN)) | u
        w = fold(o)
        for r, q in pairs:
            if w & r:
                v |= q
        o = v
    return o


def sum_full(code):
    u = 0
    for m in XMM.finditer(code):
        u |= full(int(m.group(1)))
    return u


class Body:
    """Flow of one function body: lines with effects, calls, successors."""

    def __init__(self, lines):
        self.n = n = len(lines)
        self.ops, self.dfn = [()] * n, [0] * n
        self.call = [None] * n          # callee name, IND, or None
        self.tail = [False] * n         # the line returns right after its call
        self.may = [True] * n           # the line may also skip its call/return
        self.ret = [False] * n
        self.succ = [()] * n
        self.unsafe = False
        labels = {}
        codes = [strip(l) for l in lines]
        good = covered_switches(lines)
        self.switches = (len(good), sum("RECOMP_ITAIL(_jt)" in l for l in lines))
        for i, c in enumerate(codes):
            m = LABEL.match(c)
            if m:
                labels[m.group(1)] = i
        for i, c in enumerate(codes):
            self.ops[i] = line_ops(c)
            for d, _, _ in self.ops[i]:
                self.dfn[i] |= d
            if SETJMP.search(c):
                self.unsafe = True
            calls = [m.group(1) + (m.group(2) or "") for m in DIRECT.finditer(c)]
            calls += [m.group(1) + (m.group(2) or "") for m in PLAIN_CALL.finditer(c)]
            calls += [IND] * len(ICALL.findall(c))
            if ITAIL.search(c) and i not in good:
                a = ITAIL_ARG.search(c)
                a = a.group(1).strip() if a else ""
                tb = re.match(r"^MEM32\(e\w\w \* 4 \+ 0x([0-9A-Fa-f]+)\)$", a)
                if a == "_jt":
                    # memcpy's switches (sub_0047D990): the table starts at index 1 or is
                    # reached from its end; every target is a label of the same function.
                    calls.append(IND)
                elif tb:
                    calls.append("@table:" + tb.group(1))   # its targets: read from the XBE
                elif re.match(r"^(?:MEM32\(.*\)|e\w\w)$", a):
                    calls.append(IND)   # a function pointer, or the C runtime's handlers
                else:
                    calls.append(ANY)
            if len(calls) > 1 or (calls and "xmm" in c):
                self.unsafe = True      # never seen: such a function keeps everything
            if calls:
                self.call[i] = calls[0]
            s = c.strip()
            self.ret[i] = bool(RETURN.search(c))
            cond = bool(re.search(r"\b(?:if|else|for|while|switch|case)\b", c))
            self.may[i] = cond
            out = [labels[g] for g in GOTO.findall(c) if g in labels]
            if len(out) != len(GOTO.findall(c)):
                self.unsafe = True
            falls = cond or not (self.ret[i] or re.search(r"(?:^|[;}]|\s)goto loc_[0-9A-Fa-f]+;\s*$", s))
            if falls and i + 1 < n:
                out.append(i + 1)
            self.succ[i] = tuple(out)
            self.tail[i] = self.ret[i] and bool(calls)
        self.end_falls = True           # falling off the end is a return
        # Only lines that do something matter; keep the order for the fixpoints.
        self.work = [i for i in range(n)]

    def live(self, info, out):
        """(live-in per line, lanes live after the call per line) for exit set out.
        Live-in keeps the two halves apart (TOKEN); fold() joins them."""
        n = self.n
        out = out << TOKEN
        li = [0] * (n + 1)
        li[n] = out
        after = [0] * n
        changed = True
        while changed:
            changed = False
            for i in range(n - 1, -1, -1):
                o = 0
                for s in self.succ[i]:
                    o |= li[s]
                if i == n - 1 and not self.ret[i]:
                    o |= out
                if self.ret[i]:
                    o |= out
                c = self.call[i]
                if c is not None:
                    after[i] = fold(o)
                    u, _, must, _ = info(c)
                    v = u | (o & ~(must | must << TOKEN))
                    if self.may[i]:
                        v |= o
                    o = v
                v = back(self.ops[i], o) if self.ops[i] else o
                if v != li[i]:
                    li[i] = v
                    changed = True
        return li, after

    def musts(self, info):
        """Lanes written on every path to a return (a greatest fixpoint)."""
        n = self.n
        mi = [ALL] * (n + 1)
        mi[n] = 0
        changed = True
        while changed:
            changed = False
            for i in range(n - 1, -1, -1):
                o = ALL
                for s in self.succ[i]:
                    o &= mi[s]
                if self.ret[i] or (i == n - 1):
                    o = 0 if (self.ret[i] or not self.succ[i]) else o
                c = self.call[i]
                if c is not None and not self.may[i]:
                    o |= info(c)[2]
                o |= self.dfn[i]
                if o != mi[i]:
                    mi[i] = o
                    changed = True
        return mi[0] if n else 0


def read_gen(gen):
    bodies, texts, consts = {}, {}, set()
    for root, _, files in os.walk(gen):
        for f in sorted(files):
            if not f.endswith(".c") or f == "recomp_dispatch.c":
                continue
            lines = open(os.path.join(root, f), encoding="utf-8", errors="surrogateescape").read().split("\n")
            i = 0
            while i < len(lines):
                m = re.match(r"^void (sub_[0-9A-Fa-f]+)\(void\) \{ g_esp \+= \d+; (?:/\*.*?\*/ )?\}\s*$", lines[i])
                if m:                   # recomp_stubs_unresolved.c: pops its return address only
                    bodies[m.group(1)] = ["    return;"]
                    i += 1
                    continue
                m = FUNC.match(lines[i])
                if not m:
                    i += 1
                    continue
                j = i + 1
                while j < len(lines) and lines[j] != "}":
                    j += 1
                bodies[m.group(1) + (m.group(2) or "")] = lines[i + 1:j]
                i = j + 1
    return bodies


def host_functions(paths):
    """name -> (identifiers sub_X it names, has an indirect way to call) per C function."""
    files = []
    for p in paths:
        if os.path.isdir(p):
            for r, _, fs in os.walk(p):
                files += [os.path.join(r, f) for f in fs if f.endswith((".c", ".h", ".inc", ".cpp"))]
        else:
            files.append(p)
    fns, loose = {}, set()
    for p in files:
        t = open(p, encoding="utf-8", errors="replace").read()
        t = re.sub(r"/\*.*?\*/", " ", t, flags=re.S)
        t = re.sub(r"//[^\n]*", " ", t)
        t = re.sub(r'"(?:\\.|[^"\\\n])*"', '""', t)
        pos = 0
        for m in re.finditer(r"^[A-Za-z_][^;{}()=]*?\b([A-Za-z_]\w*)\s*\(([^;{}]*)\)\s*\{", t, re.M):
            if m.start() < pos:
                continue
            d, k = 1, m.end()
            while k < len(t) and d:
                d += {"{": 1, "}": -1}.get(t[k], 0)
                k += 1
            loose |= set(re.findall(r"\bsub_[0-9A-Fa-f]+(?:_gen)?\b", re.sub(r"\bextern\b[^;]*;|^\s*void sub_\w+\(void\);", " ", t[pos:m.start()], flags=re.M)))
            fns.setdefault(m.group(1), set()).update(re.findall(r"\b[A-Za-z_]\w*\b", t[m.end():k]))
            pos = k
        loose |= set(re.findall(r"\bsub_[0-9A-Fa-f]+(?:_gen)?\b", re.sub(r"\bextern\b[^;]*;", " ", t[pos:])))
    return fns, loose


def xbe_words(path):
    d = open(path, "rb").read()
    s = set()
    for off in range(4):
        n = (len(d) - off) // 4
        s.update(struct.unpack_from("<%dI" % n, d, off))
    return s


def main():
    out_path, gen, hosts, xbe, mode = sys.argv[1], None, [], None, None
    for a in sys.argv[2:]:
        if a.startswith("--"):
            mode = a
        elif mode == "--gen":
            gen = a
        elif mode == "--host":
            hosts.append(a)
        elif mode == "--xbe":
            xbe = a
    global XBE
    XBE = Xbe(xbe)
    src = read_gen(gen)
    host, loose = host_functions(hosts)
    # A name the host defines is the hook; the lifted body it may fall back to is sub_X_gen.
    hooks = {n for n in host if re.match(r"^sub_[0-9A-Fa-f]+$", n)}
    for h in hooks:
        if h in src:
            src[h + "_gen"] = src.pop(h)
    B = {n: Body(b) for n, b in src.items()}
    # Hooks: every guest function they can reach through host helpers, in any order.
    hook_calls, hook_ind = {}, set()
    indirect_names = re.compile(r"^(recomp_lookup\w*|RECOMP_I\w+|recomp_func_t|xbox_call\w*|guest_call\w*)$")
    for h in hooks:
        seen, todo, calls = set(), [h], set()
        while todo:
            f = todo.pop()
            if f in seen:
                continue
            seen.add(f)
            for w in host.get(f, ()):
                if re.match(r"^sub_[0-9A-Fa-f]+(_gen)?$", w):
                    if w != h:
                        calls.add(w)
                elif w in host and w not in seen:
                    todo.append(w)
                if indirect_names.match(w):
                    hook_ind.add(h)
        # Calls inside a hooked routine's own file go straight to its lifted body.
        hook_calls[h] = {c for c in calls | {h + "_gen"} if c in B or c in hooks}
        if any(c not in B and c not in hooks for c in calls):
            hook_ind.add(h)
    # Functions host code outside the hooks calls by name: anything may follow.
    host_named = set(loose)
    for f, ws in host.items():
        if f not in hooks:
            host_named |= {w for w in ws if w.startswith("sub_")}
    # Address taken: a word of the XBE, or a constant in lifted code that is not a call's own.
    words = xbe_words(xbe)
    taken = set()
    lit = re.compile(r"\b0x([0-9A-Fa-f]{5,8})u?\b")
    consts = set()
    for b in src.values():
        for l in b:
            if "_jt == 0x" in l:
                continue                # a switch target: a label of this function
            c = re.sub(r"RECOMP_ABI_CALL\(\s*0x[0-9A-Fa-f]+u?", "", strip(l))
            consts.update(int(x, 16) for x in lit.findall(c))
    names = {n for n in B if not n.endswith("_gen")} | hooks
    for n in names:
        va = int(n[4:], 16)
        if va in words or va in consts:
            taken.add(n)
    unknown = (ALL, ALL, 0, ALL)
    use = {n: 0 for n in list(B) + list(hooks)}
    mod = {n: 0 for n in use}
    must = {n: ALL for n in B}
    must.update({n: 0 for n in hooks})
    out = {n: 0 for n in use}
    # What an indirect call may read: the union over every function a pointer can name, a
    # constant in the lifted code or a word of the XBE outside .text (the words in .text are
    # switch tables and instruction bytes; its instructions' constants are the first kind).
    # Not only the standard convention: sub_0008CA00 and sub_0039EF00 take xmm3 and are
    # called through the globals 0x5BF2E8 and 0x90FF90.
    # A word that only looks like a pointer (text, checksums) mostly names the middle of a
    # function, where the lifter made a second function: such an address is left out when
    # it lies between the start and the last known address of another one, unless it is
    # aligned and follows padding or a return, like every real start.
    data = XBE.data_words()
    spans = []
    addr = re.compile(r"^loc_([0-9A-Fa-f]{8}):|PUSH32\(esp, 0x([0-9A-Fa-f]{8})u\)")
    for n, lines in src.items():
        a = int(n[4:12], 16)
        if XBE.starts_function(a):
            e = max([a] + [int(x or y, 16) for l in lines for x, y in addr.findall(l)])
            spans.append((a, min(e, a + 0x10000)))
    spans.sort()

    def inside(va):
        k = bisect.bisect_left(spans, (va, 0)) - 1
        while k >= 0 and va - spans[k][0] <= 0x10000:
            if va <= spans[k][1]:
                return True
            k -= 1
        return False
    pointed = {n for n in names if int(n[4:], 16) in consts or int(n[4:], 16) in data}
    pointed = {n for n in pointed if XBE.starts_function(int(n[4:], 16)) or not inside(int(n[4:], 16))} | host_named
    ind = [0, ALL, 0, 0]
    tables = {}
    for b in B.values():
        for c in b.call:
            if c and c.startswith("@table:"):
                a, ts = int(c[7:], 16), set()
                # Words that point near the table: its entries. A target that was not
                # lifted cannot run, so only the lifted ones count.
                while XBE.word(a) and abs(XBE.word(a) - a) < 0x10000:
                    if "sub_%08X" % XBE.word(a) in use:
                        ts.add("sub_%08X" % XBE.word(a))
                    a += 4
                tables[c] = ts
    missing = {c for b in B.values() for c in b.call if c and c not in (IND, ANY) and c not in use and c not in tables}
    for n, b in B.items():
        if b.unsafe:
            use[n], mod[n], must[n] = ALL, ALL, 0

    def info(c):
        if c == IND:
            return ind
        if c in tables:
            u = m = 0
            k = ALL if tables[c] else 0
            for x in tables[c]:
                u, m, k = u | use[x], m | mod[x], k & must[x]
            return u, m, k, 0
        if c not in use:
            return unknown
        return use[c], mod[c], must[c], out[c]

    # mod: closure over the call graph
    def regs_full(mask):
        r = 0
        for k in range(8):
            if mask & full(k):
                r |= full(k)
        return r
    own = {}
    for n, b in B.items():
        m = 0
        for d in b.dfn:
            m |= d
        own[n] = regs_full(m)
        # A line the pass did not take apart may write what it names.
    for n, lines in src.items():
        for l in lines:
            c = strip(l)
            if "xmm" in c and (re.search(r"[{}]", c) or re.search(r"&\s*\(?\s*xmm", c)):
                own[n] |= sum_full(c)
    callers = {}
    for n, b in B.items():
        for c in set(x for x in b.call if x):
            callers.setdefault(c, set()).add(n)
            for x in tables.get(c, ()):
                callers.setdefault(x, set()).add(n)
    for h, cs in hook_calls.items():
        for c in cs:
            callers.setdefault(c, set()).add(h)
    for h in hook_ind:
        callers.setdefault(IND, set()).add(h)
    changed = True
    while changed:
        changed = False
        for n in use:
            m = mod[n]
            if n in B:
                m |= own[n]
                for c in set(x for x in B[n].call if x):
                    m |= info(c)[1]
            else:
                for c in hook_calls[n]:
                    m |= info(c)[1]
                if n in hook_ind:
                    m = ALL
            if m != mod[n]:
                mod[n] = m
                changed = True
    # must: greatest fixpoint
    todo = set(B)
    while todo:
        n = todo.pop()
        if B[n].unsafe:
            continue
        v = B[n].musts(info)
        if v != must[n]:
            must[n] = v
            todo |= {c for c in callers.get(n, ()) if c in B}
    # use: least fixpoint (exit set empty)
    todo = set(use)
    while todo:
        n = todo.pop()
        if n in B:
            v = ALL if B[n].unsafe else B[n].live(info, 0)[0][0] & ALL
        else:
            v = 0
            for c in hook_calls[n]:
                v |= info(c)[0]
            if n in hook_ind:
                v |= ind[0]
        if v | use[n] != use[n]:
            use[n] |= v
            todo |= callers.get(n, set())
            if n in pointed and use[n] & ~ind[0]:
                ind[0] |= use[n]
                todo |= callers.get(IND, set())
    if os.environ.get("XMMLIVE_WHY"):
        # What the taken functions read with nothing assumed about indirect calls.
        u0 = {n: 0 for n in use}
        zero = [0, 0, 0, 0]
        inf0 = lambda c: zero if c == IND else ((u0[c], mod[c], must[c], 0) if c in u0 else unknown)
        ch = True
        while ch:
            ch = False
            for n in B:
                v = B[n].live(inf0, 0)[0][0] & ALL
                if v | u0[n] != u0[n]:
                    u0[n] |= v; ch = True
        w = open(os.environ["XMMLIVE_WHY"], "w")
        for n in sorted(u0):
            if u0[n]:
                w.write("%s %08x %s %s\n" % (n, u0[n], "taken" if n in taken else "-", " ".join(sorted(callers.get(n, ()))[:4])))
        w.close()
    # out: least fixpoint, callers first
    # A function host code calls by name: no host C code reads xmm (kernel_bridge.c only
    # saves and restores them around an APC), but the host routine may itself sit inside
    # an indirect call (a kernel import), so what follows those can follow it.
    if not any(ANY in b.call for b in B.values()):
        taken |= {n for n in host_named if n in out}
    else:
        for n in out:
            out[n] = ALL
    for n, b in B.items():
        if b.unsafe:
            out[n] = ALL
            for c in set(x for x in b.call if x):
                if c in out:
                    out[c] = ALL
                elif c == IND:
                    ind[3] = ALL
    todo = set(use)
    while todo:
        n = todo.pop()
        if n in taken and ind[3] | out[n] != out[n]:
            out[n] |= ind[3]
        targets = {}
        if n in B:
            li, after = B[n].live(info, out[n])
            # What it reads can grow with what its callers want from it (a result computed
            # from an argument), and what it reads is needed before every call to it.
            if not B[n].unsafe and li[0] & ALL & ~use[n]:
                use[n] |= li[0] & ALL
                todo |= callers.get(n, set())
                if n in pointed and use[n] & ~ind[0]:
                    ind[0] |= use[n]
                    todo |= callers.get(IND, set())
            for i, c in enumerate(B[n].call):
                if c:
                    targets[c] = targets.get(c, 0) | after[i]
        else:
            # any callee may be followed by any other, then by the hook's return
            w = 0
            for c in hook_calls[n]:
                w |= info(c)[0]
            if w & ~use[n]:
                use[n] |= w
                todo |= callers.get(n, set())
                if n in pointed and use[n] & ~ind[0]:
                    ind[0] |= use[n]
                    todo |= callers.get(IND, set())
            v = out[n] | w
            if n in hook_ind:
                v |= ind[0]
                targets[IND] = v
            for c in hook_calls[n]:
                targets[c] = v
        for c in [c for c in targets if c in tables]:
            for x in tables[c]:
                targets[x] = targets.get(x, 0) | targets[c]
        for c, v in targets.items():
            if c == IND:
                if ind[3] | v != ind[3]:
                    ind[3] |= v
                    todo |= {t for t in taken if t in out}
            elif c in out and out[c] | v != out[c]:
                out[c] |= v
                todo.add(c)
    with open_if_changed(out_path) as o:
        for n in sorted(use):
            o.write("%s %x %x %x %x\n" % (n, use[n], mod[n], must[n], out[n]))
        o.write("%s %x %x %x %x\n" % (IND, *ind))
        for c in sorted(tables):
            o.write("%s %x %x %x %x\n" % (c, *info(c)))
    if os.environ.get("XMMLIVE_WHY"):
        for n in sorted(pointed):
            if use.get(n):
                print("pointed", n, "%08x" % use[n], "const" if int(n[4:], 16) in consts else "data")
    tot = sum(1 for n in B if mod[n])
    sys.stderr.write("xmmlive: %d of %d switches fully covered, %d functions with unknown jumps; not lifted: %s\n" % (
        sum(b.switches[0] for b in B.values()), sum(b.switches[1] for b in B.values()),
        sum(ANY in b.call for b in B.values()), " ".join(sorted(missing)) or "none"))
    sys.stderr.write("xmmlive: %d functions (%d unsafe), %d hooks (%d indirect), %d address-taken, %d with xmm; "
                     "out empty in %d of them, all in %d; icall use %08x out %08x\n" % (
                         len(B), sum(b.unsafe for b in B.values()), len(hooks), len(hook_ind), len(taken), tot,
                         sum(1 for n in B if mod[n] and not (out[n] & mod[n])), sum(1 for n in B if out[n] == ALL), ind[0], ind[3]))


if __name__ == "__main__":
    main()
