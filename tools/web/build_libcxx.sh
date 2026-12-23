#!/bin/bash
# A C++ library for WebAssembly with mutexes and std::filesystem, which zig's own leaves out: same sources
# (zig ships them), other settings. Threads never start there (one worker = one program), but the types exist.
#   build_libcxx.sh <out> [exceptions]     (with C++ exceptions: the translator uses them; clang does not)
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd); EH=${2:-}; mkdir -p "$1"; OUT=$(cd "$1" && pwd)
Z=$(dirname "$(dirname "$(readlink -f "$(command -v zig)")")")/lib/zig
[ -d "$Z/libcxx/src" ]
[ ! -d "$OUT" ] || chmod -R u+w "$OUT"; rm -rf "$OUT"; mkdir -p "$OUT"/{include,lib,obj}
cp -R "$Z/libcxx/include" "$OUT/include/c++"
cp "$Z"/libcxxabi/include/*.h "$OUT/include/c++/"
chmod -R u+w "$OUT/include"
sed -i.bak "13s|.*|#include <__config_site>|" "$OUT/include/c++/__config"; rm "$OUT/include/c++/__config.bak"
cat > "$OUT/include/c++/__config_site" <<'CFG'
#ifndef _LIBCPP___CONFIG_SITE
#define _LIBCPP___CONFIG_SITE
#undef _LIBCPP_ABI_VERSION
#define _LIBCPP_ABI_VERSION 1
#undef _LIBCPP_ABI_NAMESPACE
#define _LIBCPP_ABI_NAMESPACE __1
#undef _LIBCPP_ABI_FORCE_ITANIUM
#define _LIBCPP_ABI_FORCE_ITANIUM 0
#undef _LIBCPP_ABI_FORCE_MICROSOFT
#define _LIBCPP_ABI_FORCE_MICROSOFT 0
#undef _LIBCPP_HAS_THREADS
#define _LIBCPP_HAS_THREADS 1
#undef _LIBCPP_HAS_MONOTONIC_CLOCK
#define _LIBCPP_HAS_MONOTONIC_CLOCK 1
#undef _LIBCPP_HAS_TERMINAL
#define _LIBCPP_HAS_TERMINAL 0
#undef _LIBCPP_HAS_MUSL_LIBC
#define _LIBCPP_HAS_MUSL_LIBC 1
#undef _LIBCPP_HAS_THREAD_API_PTHREAD
#define _LIBCPP_HAS_THREAD_API_PTHREAD 1
#undef _LIBCPP_HAS_THREAD_API_EXTERNAL
#define _LIBCPP_HAS_THREAD_API_EXTERNAL 0
#undef _LIBCPP_HAS_THREAD_API_WIN32
#define _LIBCPP_HAS_THREAD_API_WIN32 0
#undef _LIBCPP_HAS_THREAD_API_C11
#define _LIBCPP_HAS_THREAD_API_C11 0
#undef _LIBCPP_HAS_VENDOR_AVAILABILITY_ANNOTATIONS
#define _LIBCPP_HAS_VENDOR_AVAILABILITY_ANNOTATIONS 0
#undef _LIBCPP_HAS_FILESYSTEM
#define _LIBCPP_HAS_FILESYSTEM 1
#undef _LIBCPP_HAS_RANDOM_DEVICE
#define _LIBCPP_HAS_RANDOM_DEVICE 1
#undef _LIBCPP_HAS_LOCALIZATION
#define _LIBCPP_HAS_LOCALIZATION 1
#undef _LIBCPP_HAS_UNICODE
#define _LIBCPP_HAS_UNICODE 1
#undef _LIBCPP_HAS_WIDE_CHARACTERS
#define _LIBCPP_HAS_WIDE_CHARACTERS 1
#undef _LIBCPP_HAS_TIME_ZONE_DATABASE
#define _LIBCPP_HAS_TIME_ZONE_DATABASE 0
#undef _LIBCPP_INSTRUMENTED_WITH_ASAN
#define _LIBCPP_INSTRUMENTED_WITH_ASAN 0
#undef _LIBCPP_PSTL_BACKEND_SERIAL
#define _LIBCPP_PSTL_BACKEND_SERIAL
#undef _LIBCPP_HARDENING_MODE_DEFAULT
#define _LIBCPP_HARDENING_MODE_DEFAULT 2
#undef _LIBCPP_ASSERTION_SEMANTIC_DEFAULT
#define _LIBCPP_ASSERTION_SEMANTIC_DEFAULT 2
#undef _LIBCPP_LIBC_PICOLIBC
#define _LIBCPP_LIBC_PICOLIBC 0
#undef _LIBCPP_LIBC_NEWLIB
#define _LIBCPP_LIBC_NEWLIB 0
#endif
CFG
LEAVE='cxa_exception\.cpp|cxa_exception_storage|cxa_personality|stdlib_new_delete' HOW=(-fno-exceptions)
[ -z "$EH" ] || { export WASI_EXCEPTIONS=1; LEAVE='cxa_noexception|stdlib_new_delete' HOW=(-fwasm-exceptions); }
cd "$Z/libcxx/src"
{
    ls *.cpp filesystem/*.cpp ryu/*.cpp | grep -vE 'pstl|tzdb|print\.cpp|strstream|random_shuffle' | sed "s|^|$Z/libcxx/src/|"
    ls "$Z"/libcxxabi/src/*.cpp | grep -vE "$LEAVE"
} > "$OUT/obj/list"
flags=(-std=c++23 -O2 -c "${HOW[@]}" -nostdinc++ -I"$OUT/include/c++" -I"$Z/libcxx/src" -I"$Z/libcxx/src/include" -I"$Z/libcxx/libc" -I"$Z/libcxxabi/src" -I"$Z/libcxxabi/include" -I"$Z/libunwind/include"
       -D_LIBCPP_BUILDING_LIBRARY -DLIBCXX_BUILDING_LIBCXXABI -D_LIBCXXABI_BUILDING_LIBRARY -D_LIBCPP_DISABLE_VISIBILITY_ANNOTATIONS -D_LIBCXXABI_DISABLE_VISIBILITY_ANNOTATIONS -DHAVE___CXA_THREAD_ATEXIT_IMPL=0 -w)
printf '%s\n' "${flags[@]}" > "$OUT/obj/flags"
cat > "$OUT/obj/one.sh" <<'ONE'
#!/bin/bash
f=(); while IFS= read -r l; do f+=("$l"); done < "$2/obj/flags"
"$1/llvm/wasi-cc" "${f[@]}" "$3" -o "$2/obj/$(basename "$(dirname "$3")")_$(basename "$3" .cpp).o" || echo "FAILED $3"
ONE
xargs -P 8 -n 1 bash "$OUT/obj/one.sh" "$HERE" "$OUT" < "$OUT/obj/list"
[ -z "$EH" ] || "$HERE/llvm/wasi-cc" -std=gnu11 -O2 -c -fwasm-exceptions -fdeclspec -w -I"$Z/libunwind/include" -I"$Z/libunwind/src" "$Z/libunwind/src/Unwind-wasm.c" -o "$OUT/obj/unwind.o"
zig ar rcs "$OUT/lib/libcxxweb.a" "$OUT"/obj/*.o
"$HERE/llvm/wasi-cc" -std=gnu11 -O2 -c "$HERE/posix/web_posix.c" -o "$OUT/obj/web_posix.o" && zig ar rcs "$OUT/lib/libwebposix.a" "$OUT/obj/web_posix.o"
ls -la "$OUT/lib"
