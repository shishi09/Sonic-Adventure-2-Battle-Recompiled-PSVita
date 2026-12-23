#!/bin/bash
# The few changes LLVM 23 needs to build for WebAssembly. patch.sh <llvm source copy>
set -euo pipefail
cd "$1/llvm"
sed -i.orig 's/^elseif(FUCHSIA OR UNIX OR CYGWIN)$/elseif(FUCHSIA OR UNIX OR CYGWIN OR CMAKE_SYSTEM_NAME STREQUAL "WASI")/' cmake/modules/HandleLLVMOptions.cmake
f=lib/Support/raw_socket_stream.cpp   # no sockets, and nothing here uses them
grep -q __wasi__ $f || { { echo '#ifndef __wasi__'; cat $f; echo '#endif'; } > $f.new; mv $f.new $f; }
f=lib/Support/Unix/Path.inc           # files are read, not mapped
python3 - $f <<'PY'
import sys
p = sys.argv[1]; s = open(p).read()
a = "#elif defined(__MVS__)\n  // The file system can have an arbitrary structure on z/OS"
if "defined(__wasi__)" not in s:
    assert s.count(a) == 1
    open(p, "w").write(s.replace(a, a.replace("(__MVS__)", "(__MVS__) || defined(__wasi__)")))
PY
f=../clang/lib/AST/ByteCode/Interp.cpp   # no guaranteed tail calls: older browsers don't have them
sed -i.orig 's/defined(__sparc__) || defined(__mips__)$/defined(__sparc__) || defined(__mips__) || defined(__wasm__)/' $f
grep -q '__wasm__' $f
