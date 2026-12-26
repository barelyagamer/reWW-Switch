"""Route a lifted file's memory accesses through MMIO-aware accessors.

    python mmio_rewrite.py <generated .c> <output .c> <recomp_funcs.h>

The Switch build compiles a rewritten copy of the lifted DirectSound files
(source/<target>/gen/xdk/dsound): every MEM8/16/32 and SMEM8/16/32 read
becomes MMIO_R*/(signed) MMIO_R*, and every `MEMn(addr) = value;` becomes
`MMIO_Wn(addr, value);` (port/switch/compat/mmio_switch.h). Those accessors
send the Xbox's audio registers (APU 0xFE800000, AC'97 0xFEC00000) straight to
the runtime's device models, and everything else to memory as before. That
replaces the page-fault traps of the other hosts: Ryujinx cannot deliver
those faults to the program at all, and on the console each one is a kernel
exception round trip. The generated sources are not modified.

The lifter's output only ever writes memory as a statement of its own
(`MEMn(addr) = value;`); compound assignments, address-of and increments of a
MEM*() are refused rather than guessed at.
"""
import re
import sys

ACCESS = re.compile(r'(?<![A-Za-z0-9_])(S?)MEM(8|16|32)\(')
# reWW (console run 8 profile): `esp`, `esp + k`, `esp - k`: the guest stack.
# These skipped neither the device check nor the aperture fold (~5 instructions
# per push, pop and local in the Direct3D code).
STACK_ADDR = re.compile(r'^\s*esp\s*(?:[+-]\s*(?:0x[0-9A-Fa-f]+|[0-9]+)u?\s*)?$')


def matching_paren(s, i):
    """Index of the ')' closing the '(' at s[i]."""
    depth = 0
    while i < len(s):
        c = s[i]
        if c == '(':
            depth += 1
        elif c == ')':
            depth -= 1
            if depth == 0:
                return i
        i += 1
    raise ValueError("unbalanced parentheses")


def statement_end(s, i):
    """Index of the ';' ending the expression starting at s[i] (depth 0)."""
    depth = 0
    while i < len(s):
        c = s[i]
        if c in '([':
            depth += 1
        elif c in ')]':
            depth -= 1
        elif c == ';' and depth == 0:
            return i
        i += 1
    raise ValueError("no end of statement")


def rewrite_code(s):
    """Rewrite one stretch of code (no comments or strings inside)."""
    out, i = [], 0
    while True:
        m = ACCESS.search(s, i)
        if not m:
            out.append(s[i:])
            return ''.join(out)
        out.append(s[i:m.start()])
        signed, width = m.group(1), m.group(2)
        open_at = m.end() - 1
        close = matching_paren(s, open_at)
        addr = rewrite_code(s[open_at + 1:close])
        j = close + 1
        k = j
        while k < len(s) and s[k] in ' \t':
            k += 1
        stack = STACK_ADDR.match(addr) is not None
        if k < len(s) and s[k] == '=' and s[k + 1:k + 2] != '=' and stack:
            # reWW: a stack slot is never a device register or in the tiled
            # aperture: a plain store (compat/mmio_switch.h MEMn_S).
            end = statement_end(s, k + 1)
            value = rewrite_code(s[k + 1:end]).strip()
            out.append('MEM%s_S(%s) = (uint%s_t)(%s)' % (width, addr, width, value))
            i = end
            continue
        if k < len(s) and s[k] == '=' and s[k + 1:k + 2] != '=':
            # SMEMn(addr) = v stores the same bits as MEMn(addr) = v.
            end = statement_end(s, k + 1)
            value = rewrite_code(s[k + 1:end]).strip()
            out.append('MMIO_W%s(%s, %s)' % (width, addr, value))
            i = end                      # the ';' is copied by the next round
            continue
        if k < len(s) and (s[k:k + 2] in ('++', '--') or
                           (s[k] in '+-*/%&|^<>' and s[k + 1:k + 2] == '=')):
            raise ValueError("compound assignment to MEM%s at offset %d" % (width, k))
        if stack:
            out.append('((%sint%s_t)MEM%s_S(%s))' % ('' if signed else 'u', width, width, addr))
        elif signed:
            out.append('((int%s_t)MMIO_R%s(%s))' % (width, width, addr))
        else:
            out.append('MMIO_R%s(%s)' % (width, addr))
        i = j


def rewrite(text):
    """Leave comments, strings, character constants and preprocessor lines alone."""
    out, code, i, n = [], [], 0, len(text)
    def flush():
        if code:
            out.append(rewrite_code(''.join(code)))
            code.clear()
    while i < n:
        if text.startswith('/*', i):
            end = text.index('*/', i + 2) + 2
            flush(); out.append(text[i:end]); i = end
        elif text.startswith('//', i):
            end = text.find('\n', i)
            end = n if end < 0 else end
            flush(); out.append(text[i:end]); i = end
        elif text[i] in '"\'':
            q, j = text[i], i + 1
            while text[j] != q:
                j += 2 if text[j] == '\\' else 1
            flush(); out.append(text[i:j + 1]); i = j + 1
        elif text[i] == '#' and (i == 0 or text[i - 1] == '\n'):
            end = text.find('\n', i)
            end = n if end < 0 else end
            flush(); out.append(text[i:end]); i = end
        else:
            code.append(text[i]); i += 1
    flush()
    return ''.join(out)


def main():
    src, dst, funcs = sys.argv[1:4]
    text = open(src, encoding='utf-8').read()
    include = re.compile(r'#include "(?:\.\./)*recomp_funcs\.h"')
    if not include.search(text):
        raise SystemExit("%s: no recomp_funcs.h include" % src)
    # The copy lives in the build tree: name the header by its full path, and
    # bring in the accessors after it.
    text = include.sub('#include "%s"\n#include "mmio_switch.h"' % funcs.replace('\\', '/'), text, count=1)
    # reWW: the newer lifter puts one-line comments inside statements
    # (`MEM16(edi) = 0 /* seg:es */;`), which would end the code stretch
    # before the ';'. Hold such comments as identifiers while rewriting.
    held = []
    def hold(m):
        held.append(m.group(0))
        return ' RWHELDCOMMENT%d_ ' % (len(held) - 1)
    text = re.sub(r'/\*[^\n]*?\*/(?=[^\n]*;)', hold, text)
    body = rewrite(text)
    # reT2T: D3D's fence wait (0x00495800) polls in a loop of its own; resot_fence_nap (target_hooks.c) lets threads
    # other than the title's sleep there.
    for label in ('loc_00495937',):
        body = body.replace('%s: ;\n' % label, '%s: ;\n    { extern void resot_fence_nap(void); resot_fence_nap(); }\n' % label, 1)
    # reT2T: Swap waits for the flip before the last one; one fence less there, see resot_swap_slack (target_hooks.c).
    for label in ('loc_00492118', 'loc_00492158'):
        body = body.replace('%s: ;\n    PUSH32(esp, 1);\n    PUSH32(esp, eax);\n' % label,
                            '%s: ;\n    { extern uint32_t resot_swap_slack(void); eax = eax - resot_swap_slack(); }\n    PUSH32(esp, 1);\n    PUSH32(esp, eax);\n' % label, 1)
    # reT2T: a test of the sprites' corners (RESOT_VERTEX_WATCH=1, target_hooks.c), at D3D's DrawVertices(prim, start, count).
    body = body.replace('loc_0049B3A0: ;\n', 'loc_0049B3A0: ;\n    { extern void resot_sprite_watch(void); resot_sprite_watch(); }\n', 1)
    body = re.sub(r' ?RWHELDCOMMENT(\d+)_ ?', lambda m: ' ' + held[int(m.group(1))] + ' ', body)
    if ACCESS.search(re.sub(r'/\*.*?\*/', '', body, flags=re.S)):
        raise SystemExit("%s: a MEM*() access was left unrewritten" % src)
    open(dst, 'w', encoding='utf-8').write(
        "/* Generated by port/switch/tools/mmio_rewrite.py from %s; do not edit. */\n" % src + body)


if __name__ == '__main__':
    main()
