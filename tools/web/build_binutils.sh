#!/bin/bash
# The PS Vita linker, objcopy and strip (GNU binutils with VitaSDK's patches) for WebAssembly.
#   build_binutils.sh <patched binutils source> <build>
set -euo pipefail
T=$(cd "$(dirname "$0")/llvm" && pwd); SRC=$(cd "$1" && pwd); mkdir -p "$2"; cd "$2"
export ac_cv_func_waitpid=yes ac_cv_func_wait4=yes ac_cv_func_dup2=yes ac_cv_func_getrlimit=yes ac_cv_func_getrusage=yes  # (web_posix.h has them)
"$SRC/configure" --build="$("$SRC/config.guess")" --host=wasm32-unknown-wasi --target=arm-vita-eabi --prefix=/ --with-sysroot=/ \
  --disable-nls --disable-werror --disable-separate-code --enable-interwork --disable-plugins --without-zstd --disable-libctf \
  --disable-gas --disable-gprof --disable-gprofng --disable-gdb --disable-sim --disable-shared \
  "--with-pkgversion=GNU Tools for ARM Embedded Processors" \
  CC="$T/wasi-cc" CXX="$T/wasi-cxx" AR="$T/wasi-ar" RANLIB="$T/wasi-ranlib" CC_FOR_BUILD=cc CFLAGS="-std=gnu11 -O2 -ffile-prefix-map=$SRC=binutils" LDFLAGS="-s" MAKEINFO=true
make -k -j6 MAKEINFO=true all-ld all-binutils
