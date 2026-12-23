#!/bin/bash
# The compressed-disc reader (src/installer/packed_disc.cpp) for WebAssembly, with the decompressors it needs.
#   build_disc.sh <cargo sources: zstd-sys-*, liblzma-sys-*, bzip2-sys-*> <zlib source> <out.wasm>
set -euo pipefail
R=$(cd "$(dirname "$0")/../.." && pwd); T=$R/tools/web/llvm; C=$(cd "$1" && pwd); ZL=$(cd "$2" && pwd); OUT=$3
ZS=$(echo "$C"/zstd-sys-*/zstd/lib) XZ=$(echo "$C"/liblzma-sys-*) BZ=$(echo "$C"/bzip2-sys-*/bzip2-*)
O=$(mktemp -d); trap 'rm -rf "$O"' EXIT
L=$XZ/xz/src/liblzma
xz=(-std=c99 -DHAVE_CONFIG_H=1 -DNDEBUG -I"$XZ" -I"$XZ/xz/src/common"); for d in api lzma lz check simple delta common rangecoder; do xz+=(-I"$L/$d"); done
cc() { local o; o=$O/$1_$(basename "$2" .c).o; shift; "$T/wasi-cc" -O3 -w "${@:2}" -c "$1" -o "$o"; }
for f in "$ZS"/common/*.c "$ZS"/decompress/*.c; do cc zstd "$f" -DZSTD_DISABLE_ASM -DZSTD_LEGACY_SUPPORT=0 & done; wait
for f in "$BZ"/{blocksort,huffman,crctable,randtable,compress,decompress,bzlib}.c; do cc bz "$f" -DBZ_NO_STDIO & done
for f in "$ZL"/{adler32,crc32,inflate,inffast,inftrees,uncompr,zutil}.c; do cc zlib "$f" -DHAVE_UNISTD_H & done; wait
for f in "$L"/common/{common,filter_common,filter_decoder,filter_buffer_decoder}.c "$L"/lz/lz_decoder.c "$L"/lzma/{lzma_decoder,lzma2_decoder,lzma_encoder_presets}.c "$L"/simple/*_decoder.c "$L"/simple/{simple_coder,x86,powerpc,ia64,arm,armthumb,arm64,sparc,riscv}.c "$L"/delta/delta_{common,decoder}.c; do
    [ -f "$f" ] && cc lzma "$f" "${xz[@]}" &
done; wait
echo 'void bz_internal_error(int c) { __builtin_trap(); }' > "$O/bzerr.c"; cc bz "$O/bzerr.c"
"$T/wasi-cxx" -std=c++20 -O3 -I"$ZS" -I"$L/api" -I"$BZ" -I"$ZL" -c "$R/src/installer/packed_disc.cpp" -o "$O/disc.o"
"$T/wasi-cxx" -s -mexec-model=reactor "$O"/*.o -o "$OUT"
ls -la "$OUT"
