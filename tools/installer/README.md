# Making the PS Vita installer's packages

The player's side is in [PLAYER_GUIDE.md](PLAYER_GUIDE.md) (not offered to players: they get the web page, `tools/web`); the program in `src/installer/`.

The **kit** holds what is the same on every system: this project's own objects, already compiled, the open
source libraries, and the linker's settings. Each package adds the **tools** of its system. The player's
computer translates and compiles the game's code from their disc: none of it is ever in a package.

## 1. The kit

```bash
VERSION=1.0 tools/installer/make_kit.sh <release checkout, built> <VitaSDK it was built with> <arm-vita-eabi-g++> build/kit/common
```

The release checkout needs `build/vita_obj_play` (a play build made by `tools/vita/build_vita.sh`).
`tools/installer/kit/` holds what is copied as is: licences and `expected.txt`.

## 2. The tools

In one folder per system, `build/kit/<mac|win|linux>/tools`:

| Tool | Where from |
| --- | --- |
| `clang` | LLVM 23.1.6. Windows, Linux: the official release (stripped on Linux). macOS: built from the official source, ARM target only, Release, without zlib, zstd and libxml2, `LLVM_APPEND_VC_REV=OFF` (76 MB) |
| `arm-vita-eabi-ld`, `-objcopy`, `-strip`, `vita-elf-create`, `vita-make-fself`, `vita-pack-vpk` | the VitaSDK release of each system |
| `nodtool` | [nod](https://github.com/encounter/nod) v2.0.0-alpha.12. Windows: rebuilt for `x86_64-pc-windows-gnullvm`, since the official one needs Microsoft's VCRUNTIME140 |

The same clang version everywhere: the three systems then make the same game, byte for byte in what the
console loads.

## 3. The program

SDL 3 sources (3.4.22 tested) in a folder, given as `SDL3_SOURCE` (a full path):

```bash
cmake -G Ninja -S tools/installer -B build/installer-mac -DSDL3_SOURCE=<SDL3> && ninja -C build/installer-mac installer installer_cli
```

- Windows, from any system, with [llvm-mingw](https://github.com/mstorsjo/llvm-mingw): add
  `-DCMAKE_TOOLCHAIN_FILE=$PWD/tools/installer/windows/toolchain.cmake -DMINGW=<llvm-mingw>`;
- Linux: in the system of `linux/Dockerfile` (the commands are at its top).

## 4. The packages

```bash
tools/installer/package.sh mac build/installer-mac/installer build/kit/common build/kit/mac/tools build/pkg/mac
tools/installer/package.sh win build/installer-win/installer.exe build/kit/common build/kit/win/tools build/pkg/win
tools/installer/package.sh linux build/installer-linux/installer build/kit/common build/kit/linux/tools build/pkg/linux
```

Then, for Linux, `linux/appimage.sh` in the Docker system (its use is at its top).

## When the game changes

1. Make the kit again (new `VERSION`).
2. Build once, keeping the work: `SA2B_KEEP_WORK=1 build/installer-mac/installer_cli <kit with tools> <disc> <folder>`.
3. **Test that build on a console**, then record it:
   `tools/installer/make_expected.py <folder>/work > tools/installer/kit/expected.txt`.
4. Make the kit and the packages again. From then on `installer.log` says, on any player's computer,
   how many of the files are identical to the tested build.

## Testing a package

`--auto <log> <card folder>` clicks through every step with real mouse events, and copies only to that
card. The card is any drive with folders `app` and `appmeta` (a disk image will do). `--shot <file.bmp>
<page>` takes a picture of one page. Both are described at the top of `src/installer/main.cpp`.
