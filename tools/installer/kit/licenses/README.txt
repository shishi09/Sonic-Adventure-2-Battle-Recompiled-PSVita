What is in this folder's program, and under which licence
=========================================================

Nothing of the game (no code, no art, no sound) is in this installer. It makes the game for the PS Vita
from your own disc, on your own computer. What it makes contains code translated from the game: keep it
for yourself, do not share it.

This project's own code (the window, the translator, kit/ours/*.o): PolyForm Noncommercial 1.0.0.
  Sources: https://github.com/shishi09/Sonic-Adventure-2-Battle-Recompiled-PSVita

Tools (kit/tools), used as separate programs, not modified:
  clang ............................ Apache 2.0 with LLVM exceptions   LLVM.txt
      https://github.com/llvm/llvm-project/releases/tag/llvmorg-23.1.6
  arm-vita-eabi-ld, -objcopy, -strip  GPL 3 or later (GNU binutils)    GPL-3.0.txt
      Sources, with the PS Vita changes: https://github.com/vitasdk/buildscripts (it names the exact
      binutils version and holds the patches); original: https://ftp.gnu.org/gnu/binutils/
  vita-elf-create, vita-make-fself, vita-pack-vpk ... MIT              vita-toolchain.txt
      https://github.com/vitasdk/vita-toolchain
  nodtool .......................... MIT or Apache 2.0                 nod-MIT.txt, nod-Apache.txt
      https://github.com/encounter/nod/releases/tag/v2.0.0-alpha.12

Libraries (kit/lib), linked into the game on your computer. Everything needed to link it again with
another version of them is here: the objects (kit/ours), the linker, and its settings (kit/cfg).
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

In the window itself:
  SDL 3 ............................ zlib          https://github.com/libsdl-org/SDL
  stb_truetype ..................... public domain https://github.com/nothings/stb
  Russo One, Comic Neue (fonts) .... SIL Open Font License 1.1   RussoOne-OFL.txt, ComicNeue-OFL.txt
