#!/usr/bin/env python3
"""Convert budboot.asm (rmac/jagasm syntax) to GNU as (m68k) input.

GNU as accepts Motorola operand syntax with --register-prefix-optional, so
only the directives, number literals, comments and local labels are
translated.  The instructions themselves pass through untouched.  The .org
is dropped: build.sh links the object at $E00000 instead.

Usage: rmac2gas.py budboot.asm > budboot.gas.s
"""
import re, sys

src = open(sys.argv[1]).read().splitlines()
out = []
scope = "g"
equs = {}

def numfix(s):
    # $hex -> 0x, %bin -> 0b (only when % starts a binary literal)
    s = re.sub(r'\$([0-9A-Fa-f]+)', r'0x\1', s)
    s = re.sub(r'(?<![\w)])%([01]+)\b', r'0b\1', s)
    return s

def strip_comment(line):
    # ';' starts a comment unless inside a string
    res = []
    q = None
    for ch in line:
        if q:
            res.append(ch)
            if ch == q: q = None
            continue
        if ch in '"\'':
            q = ch; res.append(ch); continue
        if ch == ';':
            break
        res.append(ch)
    return ''.join(res).rstrip()

for raw in src:
    line = strip_comment(raw)
    if not line.strip():
        continue
    m = re.match(r'^([A-Za-z_.][\w.]*)(:?)\s*(.*)$', line) if not line[0].isspace() else None
    label = None
    rest = line.strip()
    if m:
        label, colon, rest = m.group(1), m.group(2), m.group(3)
    # equ
    em = re.match(r'^\.equ\s+(.*)$', rest)
    if label and em:
        out.append(f"\t.set {label}, {numfix(em.group(1))}")
        continue
    if label:
        if label.startswith('.'):
            out.append(f"L_{scope}_{label[1:]}:")
        else:
            scope = label
            out.append(f"{label}:")
    if not rest:
        continue
    # local label references
    rest = re.sub(r'(?<![\w.])\.([A-Za-z_]\w*)\b(?!\s*\()', lambda mm: mm.group(0) if mm.group(1) in ('org','even','equ') or mm.group(1).isdigit() else f"L_{scope}_{mm.group(1)}", rest) if not re.match(r'^\.(68000|org|even)\b', rest) else rest
    op = rest.split(None, 1)
    mn = op[0]; args = op[1] if len(op) > 1 else ''
    if mn == '.68000':
        continue
    if mn == '.org':
        continue  # linked at 0xE00000 by ld
    if mn == '.even':
        out.append("\t.balign 2")
        continue
    if mn == 'dc.l':
        out.append(f"\t.long {numfix(args)}"); continue
    if mn == 'dc.w':
        out.append(f"\t.short {numfix(args)}"); continue
    if mn == 'dc.b':
        # split strings and numbers
        parts = re.findall(r'"[^"]*"|[^,]+', args)
        for p in parts:
            p = p.strip()
            if p.startswith('"'):
                out.append(f"\t.ascii {p}")
            else:
                out.append(f"\t.byte {numfix(p)}")
        continue
    out.append(f"\t{mn}\t{numfix(args)}")

print("\t.text")
print("\n".join(out))
