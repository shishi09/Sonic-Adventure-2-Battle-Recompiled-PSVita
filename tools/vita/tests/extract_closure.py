#!/usr/bin/env python3
"""Extracts translated functions and everything they call from build/gen_vita for a Mac test.

  extract_closure.py OUT.inc --roots f_X ... --stubs f_Y ...

Hooked functions get the game's own body (f_X -> f_X_orig). Stubs are left to the test."""
import argparse, glob, re

ap = argparse.ArgumentParser()
ap.add_argument('out')
ap.add_argument('--roots', nargs='+', required=True)
ap.add_argument('--stubs', nargs='*', default=[])
a = ap.parse_args()
src = {}
for path in sorted(glob.glob('build/gen_vita/dol_*.cpp')):
    lines = open(path).read().split('\n')
    i = 0
    while i < len(lines):
        m = re.match(r'void (f_[0-9A-F]{8}(?:_orig)?)\(Ctx& __restrict c\) \{$', lines[i])
        if m:
            j = i + 1
            while lines[j] != '}':
                j += 1
            src[m[1]] = '\n'.join(lines[i:j + 1])
            i = j
        i += 1
need, todo = [], list(a.roots)
while todo:
    n = todo.pop()
    if n in need or n in a.stubs:
        continue
    need.append(n)
    todo += re.findall(r'\b(f_[0-9A-F]{8})\(c\)', src.get(n + '_orig', src[n]))
with open(a.out, 'w') as f:
    for n in need:
        f.write(f'void {n}(Ctx& __restrict c);\n')
        if n + '_orig' in src:
            f.write(f'void {n}_orig(Ctx& __restrict c);\n')
    for n in need:
        if n + '_orig' in src:
            f.write(src[n + '_orig'] + '\n' + f'void {n}(Ctx& __restrict c) {{ {n}_orig(c); }}\n')
        else:
            f.write(src[n] + '\n')
print(f'{len(need)} translated functions')
