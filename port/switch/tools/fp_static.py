"""Static x87 stack translation for one lifted function (run 36).

The lifted code keeps the x87 stack in thread-local memory (g_fp_stack[8],
g_fp_top) and every fld/fmul/fstp reads and writes it through a run-time
index, so nothing stays in a register. Inside a run of code without labels,
calls or returns the stack depth is known statically, so a slot pushed in the
run becomes a numbered local (L_F[k]: constant index, a register). Slots that
existed before the run are read and written in memory as before. Before every
label, goto, call and return the live locals are written back to g_fp_stack
and g_fp_top is set, so other code sees exactly the dynamic state; after a
label or a call the run restarts from memory. Arithmetic and RECOMP_FP_PC are
untouched: the same operations in the same order. Any stack access in a form
this does not know leaves the function unchanged (translate() returns None).
"""
import re

TOKEN = re.compile(r"fp_push\(|fp_pop\(\)|fp_top\(\)|fp_st1\(\)|fp_st\((\d+)\)|"
                   r"g_fp_stack\[\(g_fp_top \+ (\d+)\) & 7u?\]|g_fp_stack\[g_fp_top\]|g_fp_top|g_fp_stack")
LABEL = re.compile(r"^loc_[0-9A-Fa-f]+: ;")
BOUNDARY = re.compile(r"\bgoto\b|\bsub_[0-9A-Fa-f]+[A-Za-z0-9_]*\(\);|RECOMP_ABI_CALL|RECOMP_ICALL|RECOMP_ITAIL|\breturn\b")
CALL = re.compile(r"\bsub_[0-9A-Fa-f]+[A-Za-z0-9_]*\(\);|RECOMP_ABI_CALL|RECOMP_ICALL")


class Unknown(Exception):
    pass


def slot(r):
    """st value at relative index r (r >= 0: local pushed in this run)."""
    if r >= 0:
        if r > 7:
            raise Unknown("depth")
        return "L_F[%d]" % r
    if r < -8:
        raise Unknown("depth")
    return "g_fp_stack[(L_fpT0 + %du) & 7u]" % (-r - 1)


class Run:
    def __init__(self):
        self.d = 0
        self.max = 0
        self.top_d = 0      # the depth g_fp_top in memory currently reflects

    def restart(self):
        self.d = 0
        self.top_d = 0

    def spill(self):
        parts = ["g_fp_stack[(L_fpT0 - %du) & 7u] = L_F[%d]" % (r + 1, r) for r in range(max(self.d, 0))]
        if self.d != self.top_d:
            parts.append("g_fp_top = (L_fpT0 - (%d)) & 7u" % self.d)
            self.top_d = self.d
        return ("{ " + "; ".join(parts) + "; }") if parts else ""

    def subst(self, code, i=0, stop=None):
        """Rewrite code[i:] up to the matching ')' if stop; returns (text, end)."""
        out = []
        depth = 0
        while i < len(code):
            m = TOKEN.search(code, i)
            # find a closing paren before the next token when inside fp_push(...)
            if stop:
                j = i
                nxt = m.start() if m else len(code)
                while j < nxt:
                    c = code[j]
                    if c == '(':
                        depth += 1
                    elif c == ')':
                        if depth == 0:
                            out.append(code[i:j])
                            return "".join(out), j + 1
                        depth -= 1
                    j += 1
            if not m:
                out.append(code[i:])
                return "".join(out), len(code)
            out.append(code[i:m.start()])
            t = m.group(0)
            if t == "fp_push(":
                inner, end = self.subst(code, m.end(), stop=True)
                out.append("(%s = (%s))" % (slot(self.d), inner))
                self.d += 1
                self.max = max(self.max, self.d)
                i = end
                continue
            if t == "fp_pop()":
                out.append("((void)0)")
                self.d -= 1
            elif t == "fp_top()" or t == "g_fp_stack[g_fp_top]":
                out.append(slot(self.d - 1))
            elif t == "fp_st1()":
                out.append(slot(self.d - 2))
            elif m.group(1) is not None:
                out.append(slot(self.d - 1 - int(m.group(1))))
            elif m.group(2) is not None:
                out.append(slot(self.d - 1 - int(m.group(2))))
            elif t == "g_fp_top":
                # a read of TOP (status word): the physical top now; assignments are unknown
                rest = code[m.end():m.end() + 3]
                if re.match(r"\s*=[^=]", rest):
                    raise Unknown("g_fp_top assignment")
                out.append("((L_fpT0 - (%d)) & 7u)" % self.d)
            else:
                raise Unknown(t)
            i = m.end()
        return "".join(out), i


def preprocessor_lines(body):
    """Indexes of #-directive lines and their backslash continuations."""
    pp, cont = set(), False
    for k, l in enumerate(body):
        if cont or l.lstrip().startswith("#"):
            pp.add(k)
            cont = l.rstrip().endswith("\\")
        else:
            cont = False
    return pp


def translate(body):
    """body: the function's lines between its braces. A new list, or None."""
    pp = preprocessor_lines(body)
    code_lines = [l.partition("/*")[0] for k, l in enumerate(body) if k not in pp]
    ops = sum(len(TOKEN.findall(l)) for l in code_lines)
    bounds = sum(1 for l in code_lines if LABEL.match(l) or BOUNDARY.search(l))
    if ops < 12 or ops < 3 * bounds:
        return None
    run = Run()
    out = ["    double L_F[8]; uint32_t L_fpT0 = (uint32_t)g_fp_top; (void)L_F;"]
    try:
        for k, line in enumerate(body):
            if k in pp:
                out.append(line)
                continue
            code, sep, comment = line.partition("/*")
            if LABEL.match(line):
                out.append("    " + run.spill())
                out.append(line)
                out.append("    L_fpT0 = (uint32_t)g_fp_top;")
                run.restart()
                continue
            boundary = BOUNDARY.search(code)
            if boundary:
                # the operands of this line (a compare, a pushed argument) use
                # the state before it; any x87 access on such a line is unusual
                if TOKEN.search(code):
                    raise Unknown("x87 access on a boundary line")
                out.append("    " + run.spill())
                out.append(line)
                if CALL.search(code):
                    out.append("    L_fpT0 = (uint32_t)g_fp_top;")
                    run.restart()
                continue
            new, _ = run.subst(code)
            out.append(new + sep + comment)
        out.append("    " + run.spill())   # falling off the end
    except Unknown:
        return None
    return out


# reWW (2026-12-14): whole-function depths. In a function without calls, the
# stack depth at each label is usually the same on every path into it (the
# compiler balanced it). Then the pushed slots stay numbered locals across
# labels and branches: L_F[k] is the slot k pushes below the entry top, the
# slots that existed at entry stay in memory, and g_fp_stack/g_fp_top are
# written only at the returns. Any label reached with two depths, any call,
# computed jump or unknown form: None (the run-by-run translate() is used).
GOTO_TO = re.compile(r"\bgoto\s+(loc_[0-9A-Fa-f]+)\s*;")
ANY_GOTO = re.compile(r"\bgoto\b")
RETURN = re.compile(r"\breturn\b")
OPAQUE_FLOW = re.compile(r"RECOMP_ITAIL|RECOMP_DISPATCH|\bsetjmp\b|\blongjmp\b|\bswitch\b")
# Griffin fix (2026-12-28): `if (cond) { ...; sub_X(); return; }` is a conditional
# tail jump: when the condition is false the code after it goes on with the same
# depth. It was taken for the end of the path, so everything behind it was left
# out: sub_004824BE (it leaves one more value) counted as "no change", and its
# caller, the game's exp(), read the wrong slot: exp(x) = 1 for small x. Every
# speed with drag stayed at 0: the Griffin hung in the air.
COND = re.compile(r"^\s*if\b")
UNCOND = re.compile(r"^\s*goto\s+loc_[0-9A-Fa-f]+\s*;\s*$")


CALLEE = re.compile(r"RECOMP_ABI_CALL\(\s*0x[0-9A-Fa-f]+u?\s*,\s*(sub_[0-9A-Fa-f]+)\s*\)|\b(sub_[0-9A-Fa-f]+)\(\);")


def _call_delta(code, deltas):
    """The x87 depth change of the call on this line (deltas: callee -> change)."""
    if deltas is None or RECOMP_ICALL_RE.search(code):
        raise Unknown("call")
    ms = CALLEE.findall(code)
    if len(ms) != 1:
        raise Unknown("call form")
    name = ms[0][0] or ms[0][1]
    if name not in deltas:
        raise Unknown("callee delta")
    return deltas[name]


RECOMP_ICALL_RE = re.compile(r"RECOMP_ICALL")


def _depths(body, pp, deltas=None, rets=None):
    """Depth (pushes since entry) at every label, or raise Unknown. rets: the
    depths at the returns are added to it."""
    at = {}
    for _ in range(6):
        changed = False
        run = Run()
        d = 0
        if rets is not None:
            rets.clear()
        for k, line in enumerate(body):
            if k in pp:
                continue
            code = line.partition("/*")[0]
            m = LABEL.match(line)
            if m:
                name = line.split(":")[0]
                if d is None:
                    d = at.get(name)
                elif name in at and at[name] != d:
                    raise Unknown("label depth")
                elif name not in at:
                    at[name] = d
                    changed = True
                continue
            if d is None:
                continue                 # unreachable until a label, or reached only later
            if OPAQUE_FLOW.search(code):
                raise Unknown("flow")
            if CALL.search(code):
                if TOKEN.search(code):
                    raise Unknown("x87 access on a call line")
                after = d + _call_delta(code, deltas)
                if after < -8 or after > 8:
                    raise Unknown("depth")
                if RETURN.search(code):  # a tail call
                    if rets is not None:
                        rets.add(after)
                    if not COND.match(code):
                        d = None
                elif COND.match(code) and after != d:
                    raise Unknown("conditional call changes the depth")
                else:
                    d = after
                continue
            g = GOTO_TO.search(code)
            if ANY_GOTO.search(code) and not g:
                raise Unknown("computed goto")
            if g or RETURN.search(code):
                if TOKEN.search(code):
                    raise Unknown("x87 access on a branch line")
                if g:
                    t = g.group(1)
                    if t in at and at[t] != d:
                        raise Unknown("goto depth")
                    if t not in at:
                        at[t] = d
                        changed = True
                if RETURN.search(code) and rets is not None:
                    rets.add(d)
                if UNCOND.match(code) or (RETURN.search(code) and not COND.match(code)):
                    d = None
                continue
            run.d = d
            run.subst(code)
            d = run.d
            if d < -8 or d > 8:
                raise Unknown("depth")
        if not changed:
            if rets is not None and d is not None:
                rets.add(d)              # falling off the end
            return at
    raise Unknown("no fixpoint")


def body_delta(body, deltas):
    """The function's x87 depth change (the same at every return), or None."""
    pp = preprocessor_lines(body)
    rets = set()
    try:
        _depths(body, pp, deltas, rets)
    except Unknown:
        return None
    return rets.pop() if len(rets) == 1 else (0 if not rets else None)


def translate_cfg(body, deltas=None):
    pp = preprocessor_lines(body)
    code_lines = [l.partition("/*")[0] for k, l in enumerate(body) if k not in pp]
    if not any(LABEL.match(l) for l in code_lines) and not any(CALL.search(l) for l in code_lines):
        return None                      # straight-line: translate() already does it all
    if sum(len(TOKEN.findall(l)) for l in code_lines) < 8:
        return None
    try:
        at = _depths(body, pp, deltas)
        run = Run()
        out = ["    double L_F[8]; uint32_t L_fpT0 = (uint32_t)g_fp_top; (void)L_F;"]
        d = 0
        for k, line in enumerate(body):
            if k in pp:
                out.append(line)
                continue
            code, sep, comment = line.partition("/*")
            if LABEL.match(line):
                name = line.split(":")[0]
                d = at.get(name, d)      # None: no path leads here (left as it is)
                out.append(line)
                continue
            if d is None:
                out.append(line)         # unreachable text (no x87 tokens: checked above)
                continue
            if CALL.search(code):
                # the callee sees the dynamic stack: live locals out, top set; after
                # it, the values it left (a float result) come back in as locals
                run.d, run.top_d = d, None
                out.append("    " + run.spill())
                out.append(line)
                if RETURN.search(code):
                    if not COND.match(code):
                        d = None
                    continue
                d += _call_delta(code, deltas)
                if d > 0:
                    out.append("    " + " ".join("L_F[%d] = g_fp_stack[(L_fpT0 - %du) & 7u];" % (r, r + 1) for r in range(d)))
                continue
            if GOTO_TO.search(code) or RETURN.search(code):
                if RETURN.search(code):
                    run.d, run.top_d = d, None   # a call may have moved the stored top
                    out.append("    " + run.spill())
                out.append(line)
                if UNCOND.match(code) or (RETURN.search(code) and not COND.match(code)):
                    d = None
                continue
            run.d = d
            new, _ = run.subst(code)
            d = run.d
            out.append(new + sep + comment)
        if d is not None:
            run.d, run.top_d = d, None
            out.append("    " + run.spill())   # falling off the end
    except Unknown:
        return None
    return out
