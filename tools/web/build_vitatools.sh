#!/bin/bash
# vita-elf-create, vita-make-fself and vita-pack-vpk (vita-toolchain) for WebAssembly, with the libraries they use.
#   build_vitatools.sh <folder with vita-toolchain-*, libelf-*, yaml-*, zlib-*, libzip-*> <build>
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd); T=$HERE/llvm; X=$(cd "$1" && pwd); mkdir -p "$2"; cd "$2"
V=$(echo "$X"/vita-toolchain-*) ELF=$(echo "$X"/libelf-*) YAML=$(echo "$X"/yaml-*) ZL=$(echo "$X"/zlib-*) ZIP=$(echo "$X"/libzip-*)
CC=("$T/wasi-cc" -O2 -std=gnu99 -fno-strict-aliasing -w)
mkdir -p inc elf yaml zlib vita
# libelf: its configure is from 1998 and can't cross-compile; the answers it needs, for a 32-bit machine
if [ ! -f elf/config.h ]; then
    (cd elf && env ac_cv_sizeof_short=2 ac_cv_sizeof_int=4 ac_cv_sizeof_long=4 ac_cv_sizeof_long_long=8 ac_cv_sizeof___int64=0 ac_cv_prog_cc_works=yes ac_cv_prog_cc_cross=yes \
        CC="$T/wasi-cc" CFLAGS="-O2 -std=gnu89 -w -Wno-implicit-int -Wno-implicit-function-declaration -Wno-return-type" RANLIB=true "$ELF/configure" --host=arm-none-linux --disable-shared --disable-nls > configure.log 2>&1)
fi
for f in "$ELF"/lib/*.c; do "${CC[@]}" -DHAVE_CONFIG_H -Ielf -Ielf/lib -I"$ELF/lib" -c "$f" -o "elf/$(basename "$f" .c).o" & done; wait
mkdir -p inc/libelf; cp "$ELF"/lib/{libelf,gelf,nlist}.h inc/libelf/; cp elf/lib/sys_elf.h inc/libelf/; cp inc/libelf/*.h inc/
for f in "$YAML"/src/*.c; do
    "${CC[@]}" -DYAML_VERSION_MAJOR=0 -DYAML_VERSION_MINOR=2 -DYAML_VERSION_PATCH=2 '-DYAML_VERSION_STRING="0.2.2"' -I"$YAML/include" -c "$f" -o "yaml/$(basename "$f" .c).o" &
done; wait
for f in "$ZL"/*.c; do "${CC[@]}" -DHAVE_UNISTD_H -I"$ZL" -c "$f" -o "zlib/$(basename "$f" .c).o" & done; wait
zig ar rcs libz.a zlib/*.o
if [ ! -f zip/lib/libzip.a ]; then
    cmake -G Ninja -S "$ZIP" -B zip -DCMAKE_TOOLCHAIN_FILE="$T/toolchain.cmake" -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_FLAGS=-w -DBUILD_SHARED_LIBS=OFF \
        -DZLIB_INCLUDE_DIR="$ZL" -DZLIB_LIBRARY="$PWD/libz.a" -DENABLE_COMMONCRYPTO=OFF -DENABLE_GNUTLS=OFF -DENABLE_MBEDTLS=OFF -DENABLE_OPENSSL=OFF \
        -DENABLE_WINDOWS_CRYPTO=OFF -DENABLE_BZIP2=OFF -DENABLE_LZMA=OFF -DENABLE_ZSTD=OFF -DBUILD_TOOLS=OFF -DBUILD_REGRESS=OFF -DBUILD_OSSFUZZ=OFF \
        -DBUILD_EXAMPLES=OFF -DBUILD_DOC=OFF > zip.log 2>&1
    ninja -C zip zip >> zip.log 2>&1
fi
I=(-DUSE_BUNDLED_ENDIAN_H -DHAVE_STRNDUP -I"$V/src" -I"$V/src/build" -I"$V/src/utils" -Iinc -I"$YAML/include" -I"$ZL" -I"$ZIP/lib" -Izip)
S=$V/src
lib=("$S"/utils/{yamltree,yamltreeutil,sha256}.c "$S"/vita-{export-parse,import,import-parse}.c)
L=(-s)
"${CC[@]}" "${I[@]}" "$S"/vita-elf-create/*.c "$S"/utils/{varray,yamlemitter,strndup}.c "${lib[@]}" yaml/*.o elf/*.o "${L[@]}" -o vita-elf-create.wasm &
"${CC[@]}" "${I[@]}" "$S"/vita-make-fself/vita-make-fself.c "${lib[@]}" yaml/*.o libz.a "${L[@]}" -o vita-make-fself.wasm &
"${CC[@]}" "${I[@]}" "$S"/vita-pack-vpk/vita-pack-vpk.c zip/lib/libzip.a libz.a "${L[@]}" -o vita-pack-vpk.wasm &
wait; ls -la ./*.wasm
