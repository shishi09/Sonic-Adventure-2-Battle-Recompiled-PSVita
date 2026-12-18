#!/bin/bash
# Wave 87 self-test on the Mac: the cutscene test mode driven by the game's own eventD state machine
# (01009018 and 0100406C taken from the local build tree, everything they call replaced by a stub).
set -e
cd "$(dirname "$0")/../../.."
OUT=build/w87_test
mkdir -p "$OUT"
python3 - "$OUT/event.inc" <<'PY'
import re, sys
L = open('build/gen_vita/rel_eventD_00.cpp').read().split('\n')
out = []
for name in ('m80_0100406C', 'm80_01009018'):
    i = L.index(f'void {name}(Ctx& __restrict c) {{')
    out += L[i:L.index('}', i) + 1]
s = '\n'.join(out)
s = re.sub(r'g_vita->dolFuncs\[\d+u\]\(c\);', 'stub(c);', s)
s = re.sub(r'(?<!void )m80_(?!0100406C)[0-9A-F]{8}\(c\);', 'stub(c);', s)
open(sys.argv[1], 'w').write(s + '\n')
PY
clang++ -std=gnu++20 -O1 -g -w -Isrc -Ibuild/gen_vita -I"$OUT" -Itools/vita/tests \
    tools/vita/tests/test_w87.cpp -o "$OUT/test_w87"
"$OUT/test_w87"
