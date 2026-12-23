#!/bin/bash
# The installer's own part (disc, translator, pictures: src/installer/web.cpp) for WebAssembly.  build_translate.sh <out.wasm>
set -euo pipefail
R=$(cd "$(dirname "$0")/../.." && pwd); OUT=$1; O=$(mktemp -d); trap 'rm -rf "$O"' EXIT
export WASI_EXCEPTIONS=1
for f in installer/web installer/engine installer/art launcher/disc recompiler/image recompiler/analyze recompiler/emit recompiler/build; do
    "$R/tools/web/llvm/wasi-cxx" -std=c++20 -O2 -I"$R/src" -c "$R/src/$f.cpp" -o "$O/$(basename $f).o" &
done
wait
"$R/tools/web/llvm/wasi-cxx" -s "$O"/*.o -o "$OUT"
ls -la "$OUT"
