#!/bin/bash
# Waves 88 and 88b self-test on the Mac: cutscene 0015 shadow fix on the disc's own files.
set -e
cd "$(dirname "$0")/../../.."
OUT=build/w88_test
mkdir -p "$OUT"
python3 - "$OUT" <<'PY'
import sys, struct
sys.path.insert(0, 'tools')
import prs
out = sys.argv[1]
rd = lambda n: bytes(prs.decompress(open(f'orig/disc/event/{n}.prs', 'rb').read()))
open(f'{out}/e0015.bin', 'wb').write(rd('e0015'))
for e in ('0014', '0015'):  # every texture: format, size, data
    t = rd(f'e{e}texture'); n = struct.unpack('>H', t[10:12])[0]; i = -1; o = b''
    for k in range(n):
        i = t.find(b'GVRT', i + 1); w, h = struct.unpack('>HH', t[i+12:i+16]); f = t[i+11]
        d = t[i+16:i+16 + (w*h//2 if f == 14 else w*h*2)]
        name = t[14+38*k:42+38*k].split(b'\0')[0]
        o += struct.pack('<5I', f, w, h, {b'scity_kage32': 1, b'miu64_ce001': 2}.get(name, 0), len(d)) + d
    open(f'{out}/tex{e}.bin', 'wb').write(o)
PY
clang++ -std=gnu++20 -O1 -g -Wall -fsanitize=address,undefined -Isrc tools/vita/tests/test_w88.cpp -o "$OUT/test_w88"
"$OUT/test_w88" "$OUT"
