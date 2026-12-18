#!/usr/bin/env python3
"""Wave 56: builds tools/vita/hot_sections.ld (link order of the hot functions) from Vita boot logs.

usage (repo root, after compiling build/gen_vita with tools/vita/cc_dol_fs.sh):
    python3 tools/vita/gen_hot_sections.py build/boot_wave4*.log build/boot_wave5*.log
Weights: [top10] self % plus 5 % of [incl]; functions under 0.5 are left out.
"""
import collections, glob, re, subprocess, sys

logs = sys.argv[1:] or sorted(glob.glob('build/boot_wave*.log'))
w = collections.Counter()
for p in logs:
    for line in open(p, errors='ignore'):
        scale = 1.0 if '[top10]' in line else 0.05 if '[incl]' in line else 0.0
        if not scale:
            continue
        for m in re.finditer(r'(80[0-9A-F]{6})(?:\(([A-Za-z0-9_]+)\))?:([0-9.]+)%', line):
            a, n, v = m.group(1), m.group(2), float(m.group(3))
            if a.startswith('800001') or a == '800F3710':  # profiler phase tags, retrace spin
                continue
            w[(a, n or '')] += v * scale
hot = [k for k, v in sorted(w.items(), key=lambda x: -x[1]) if v >= 0.5]

have = set()
for o in glob.glob('build/vita_obj/dol/dol_*.o'):
    out = subprocess.run(['/opt/homebrew/opt/llvm/bin/llvm-objdump', '-h', o], capture_output=True, text=True).stdout
    have.update(re.findall(r'\s\.text\.(_ZN2rt\d+f_[0-9A-F]{8}(?:_orig)?ERNS_3CtxE)\s', out))
lines = ['.text : {']
for a, name in hot:
    if name:
        lines.append(f'  *(.text.*hle_{name}*)')
    for sym in (f'f_{a}', f'f_{a}_orig'):
        sec = f'_ZN2rt{len(sym)}{sym}ERNS_3CtxE'
        if sec in have:
            lines.append(f'  *(.text.{sec})')
lines.append('}')
open('tools/vita/hot_sections.ld', 'w').write('\n'.join(lines) + '\n')
print(f'{len(hot)} hot functions from {len(logs)} logs -> tools/vita/hot_sections.ld ({len(lines) - 2} entries)')
if not have:
    print('warning: no per-function sections found; compile build/gen_vita with tools/vita/cc_dol_fs.sh first')
