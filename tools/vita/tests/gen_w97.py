#!/usr/bin/env python3
"""Turns the pixel shaders (Cg) of vita_gx.cpp and vita_pixel_fast.h into C++ functions for test_w97.cpp."""
import re, sys
gx, fast = open('src/vita/vita_gx.cpp').read(), open('src/vita/vita_pixel_fast.h').read()
def src(text, name):
    return re.search(name + r' = R"\((.*?)\)"', text, re.S).group(1)
out = []
for text, name in ((gx, 'kCgFragOpaqueSrc'), (gx, 'kCgFragAlphaSrc'), (fast, 'kCgFragTexColSrc'), (fast, 'kCgFragTexColGreaterSrc')):
    s = src(text, name)
    body = s[s.index('{') + 1:s.rindex('}')].replace('discard', 'return DROPPED')
    args = 'float2 vUv, float4 vCol, float4 uTex, float uTexMode, float2 uAlphaTest'
    out.append(f'float4 {name}_run({args}) {{{body}}}')
open(sys.argv[1], 'w').write('\n'.join(out))
