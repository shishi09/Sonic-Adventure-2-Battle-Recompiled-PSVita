What this web page contains, and under which licence
====================================================

Nothing of the game (no code, no art, no sound) is on this site. The page makes the game for the PS Vita
from your own disc, inside your own browser, and sends nothing anywhere. What it makes contains code
translated from the game: keep it for yourself, do not share it.

This project's own code (the page, the translator, ours/*.o in the kit): PolyForm Noncommercial 1.0.0.
  Sources: https://github.com/shishi09/Sonic-Adventure-2-Battle-Recompiled-PSVita

Programs, compiled to WebAssembly (bin/). The few changes this takes, and the scripts that build every one
of them from the original sources, are in build-scripts.zip, next to this file.
  clang 23.1.6 ..................... Apache 2.0 with LLVM exceptions   LLVM.txt
      https://github.com/llvm/llvm-project/releases/tag/llvmorg-23.1.6
  arm-vita-eabi-ld, -objcopy, -strip  GPL 3 or later (GNU binutils 2.46.1)  GPL-3.0.txt
      https://ftp.gnu.org/gnu/binutils/  with the PS Vita patches of https://github.com/vitasdk/buildscripts
  vita-elf-create, vita-make-fself, vita-pack-vpk ... MIT              vita-toolchain.txt
      https://github.com/vitasdk/vita-toolchain  (commit b91658c), with inside them:
      libelf 0.8.13 ................ LGPL 2        libelf-LGPL-2.txt
      libyaml, libzip, zlib ........ MIT, BSD, zlib   libyaml.txt, libzip.txt, zlib.txt
  All of them hold LLVM's C++ library and wasi-libc (as shipped with Zig): Apache 2.0 with LLVM exceptions, MIT.

Reading disc images (disc.wasm): zstd (BSD), liblzma (0BSD), bzip2, zlib: zstd.txt, liblzma.txt, bzip2.txt, zlib.txt

Libraries (in bin/kit.bin), linked into the game in your browser. Everything needed to link it again with
another version of them is there: the objects, the linker, and its settings.
  vitaGL ........................... LGPL 3        https://github.com/Rinnegatamante/vitaGL
  vitaShaRK ........................ LGPL 3        https://github.com/Rinnegatamante/vitaShaRK
  SceShaccCgExt .................... LGPL 2.1      https://github.com/bythos14/SceShaccCgExt
  pthread-embedded ................. LGPL 2.1      https://github.com/vitasdk/pthread-embedded
  math-neon ........................ MIT           https://github.com/Rinnegatamante/math-neon
  taiHEN (stubs) ................... MIT           https://github.com/yifanlu/taiHEN
  vita-headers (Sce* stubs) ........ MIT           https://github.com/vitasdk/vita-headers
  newlib ........................... BSD-like      https://github.com/vitasdk/newlib
  libgcc, libstdc++ ................ GPL 3 with the GCC runtime exception (GCC-runtime-exception.txt)
      https://gcc.gnu.org/gcc-15/

Fonts: Russo One, Comic Neue ....... SIL Open Font License 1.1   RussoOne-OFL.txt, ComicNeue-OFL.txt
