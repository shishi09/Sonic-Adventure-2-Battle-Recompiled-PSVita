#!/usr/bin/env python3
"""Copies translated function bodies out of build/gen_vita/dol_*.cpp for the Mac self-tests.

usage: extract_gen.py <gen_dir> <out.inc> f_8013C6A4 f_8010AF3C_orig ...
The translated code is derived from the game disc, so it is never committed: the tests
regenerate their gen.inc from the local build tree.
"""
import glob, re, sys

gen_dir, out, names = sys.argv[1], sys.argv[2], sys.argv[3:]
src = {}
for path in sorted(glob.glob(f"{gen_dir}/dol_*.cpp")):
    lines = open(path).read().split("\n")
    i = 0
    while i < len(lines):
        m = re.match(r"void (f_[0-9A-F]{8}(?:_orig)?)\(Ctx& __restrict c\) \{$", lines[i])
        if m:
            j = i + 1
            while lines[j] != "}":
                j += 1
            src[m.group(1)] = "\n".join(lines[i:j + 1])
            i = j
        i += 1
with open(out, "w") as f:
    for n in names:
        if n not in src:
            sys.exit(f"missing {n}")
        f.write(src[n] + "\n")
print(f"wrote {len(names)} functions to {out}")
