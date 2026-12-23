# The installer as a web page

The page does what the graphical installer does (`tools/installer`), inside the player's browser: it reads
their disc image, translates the game's program to C++, compiles it for the PS Vita, makes the `.vpk` and copies
everything to the console's card. Nothing to install, nothing for Windows to block, and nothing leaves the
computer: the page is made of static files, and its Content-Security-Policy only lets it talk to its own site.

The compiler, the linker and the Vita tools are the installer's, built for WebAssembly. Given the same disc they
give the same bytes: the 272 objects, the 94 modules and the 95 fingerprints of the tested build.

## What is here

| | |
|---|---|
| `site/` | the page: `app.js` (screens), `prepare-worker.js` (disc, translation), `engine.js` + `tool-worker.js` (compile, link, pack), `copy-worker.js` (the card, or a `.zip`), `wasi.js` (runs a command-line program on files in memory) |
| `llvm/`, `posix/` | how LLVM and the others are built with `zig cc` for `wasm32-wasi`, and the few functions they miss there |
| `build_*.sh` | one per thing to build |
| `test/` | `serve.py`, the local server (`/fake.html`: the page with a pretend card, for browsers without a folder window); `build.mjs` compares `engine.js` with a native run; `zip.mjs` makes the `.zip` outside a browser; `safari.swift` opens the page in Safari's engine and says why it stopped |
| `../../src/installer/web.cpp`, `packed_disc.cpp` | our C++ side: steps 1 to 3; reading `.rvz`, `.wia`, `.gcz`, `.ciso` |

## Building it

Needs `zig` 0.16, `cmake`, `ninja`, `python3`, and the kit (`tools/installer`, in `build/kit/common`). Everything
goes to `build/web`, never committed.

1. `build_libcxx.sh build/web/libcxx`, then `build_libcxx.sh build/web/libcxx-eh exceptions`
2. clang: copy LLVM 23.1.6's sources to `build/web/llvm-src`, `llvm/patch.sh` it, `llvm/configure.sh`, `ninja clang`
3. `build_binutils.sh` (binutils 2.46.1 with vitasdk's patches), `build_vitatools.sh`
4. `build_translate.sh build/web/translate.wasm`, `build_disc.sh <cargo sources> <zlib> build/web/disc.wasm`
5. `build_site.sh`: puts the page together in `build/web/site` (about 29 MB), and refuses to when a file holds a path
   of the computer it was built on

`test/serve.py` shows it on http://localhost:8462. Any static host will do; no special headers are needed (the
page uses no shared memory: each worker runs whole programs of its own).

## Putting it online

GitHub Pages serves the branch `gh-pages`: the content of `build/web/site` plus an empty `.nojekyll`, in a
branch that shares nothing with `master`. Its address: https://shishi09.github.io/Sonic-Adventure-2-Battle-Recompiled-PSVita/

## Good to know

- Writing to the card needs `showDirectoryPicker`: Chrome, Edge and their family. Other browsers get a `.zip`.
- A compiler takes up to 530 MB: `poolSize()` in `tools.js` decides how many run at once. When one crashes for lack
  of memory, its file is done again with one compiler less.
- The prepared game stays in the browser's private storage for the page, so that closing the tab costs nothing.
- **Safari can't be used**, and the page says so. Its optimiser (27.2, on an M5) gets some of clang's functions wrong:
  wrong objects, "Out of bounds memory access", or the page dies, which looks like a lack of memory and is not. With
  a new clang for each file 271 of the 272 came out right, the last one crashed one time in three. To look into it
  again, Safari's command-line engine is in every Mac (`JavaScriptCore.framework/Versions/Current/Helpers/jsc`):
  `--useOMGJIT=0` turns that optimiser off and everything comes out right; `--omgAllowlist=<file>` keeps it to some
  functions, numbered without the 28 imported ones (33867, `SSAUpdaterImpl::FindAvailableVals`, is wrong on its own).
- `objcopy` and `strip` are never given their own input as output: it takes `dup()`, which WASI doesn't have.
