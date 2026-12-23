# Sonic Adventure 2: Battle on the PS Vita

This guide builds the PS Vita version from **your own disc** and installs it on your console.

**No game data and no game code is provided, translated or not.** The installable file (`.vpk`) and
the code modules (`.suprx`) you make here contain code translated from the game: keep them for
yourself, do not share them.

**The easy way: [the installer page](VITA_INSTALLER.md)**, in Edge or Chrome, does everything below for you.
This guide is for building it by hand.

## What you need

**The game:** a disc image of the **USA** version (`GSNE8P`), as a plain `.iso`. Compressed images
(`.rvz`...) must be converted first. The size and checksums are in [SETUP.md](SETUP.md). The
European and Japanese versions do not work.

**The Vita:**

- a PS Vita that runs homebrew (HENkaku / h-encore), with [VitaShell](https://github.com/TheOfficialFloW/VitaShell);
- about 1.6 GB free on `ux0:`;
- `libshacccg.suprx`, Sony's shader compiler, in `ur0:data/`. Many homebrew games need it, so you may
  already have it. If not, the homebrew app ShaRKF00D gets it from the console itself;
- recommended: [PSVshell](https://github.com/Electry/PSVshell), to run at 500 MHz (see [Speed](#speed)).

"Enable Unsafe Homebrew" is not needed.

**The computer:** these steps were tested on a Mac with Apple Silicon. You need:

- Python 3, and Apple's command line tools (`xcode-select --install`);
- LLVM: `brew install llvm`. With a clang++ in another place, set `VITA_CLANG` to its path;
- Docker, for example `brew install colima docker`, then `colima start`. Keep the project inside your
  home folder: Colima does not see the others;
- about 5 GB free, the Docker image included.

**On Linux** (tested on Ubuntu 24.04, in an ARM container only; Windows should work the same way inside
WSL2, untested):

- Python 3 and Docker (`sudo apt install python3 docker.io`);
- a recent LLVM (**22** was tested): Ubuntu's own `clang` (18) is too old and stops with
  `unknown argument: '-fwrapv-pointer'`. Get one from [apt.llvm.org](https://apt.llvm.org), then give
  its name before the build commands, for example `export VITA_CLANG=clang++-22`;
- use `clang++-22` (or your version) instead of `clang++` to build the recompiler;
- on a PC (x86), `--platform linux/amd64` in the Docker command is not needed;
- `deploy_usb.sh` is for the Mac: copy the files by hand (step 2).

## 1. Build

Run everything from the project's folder. On the Mac used for testing it took about 20 minutes, most of
it in the last command, without counting the downloads. A few `[RETRY]` lines are normal.

Extract the game's program from your disc, into `orig/`:

```bash
python3 tools/extract.py "/path/to/your disc.iso"
```

Build the recompiler:

```bash
mkdir -p build && clang++ -std=c++20 -O2 -Isrc tools/recomp/sa2recompile.cpp src/recompiler/*.cpp -o build/sa2recompile
```

Translate the game to C++ (`--vita` matters: without it the result is for the PC):

```bash
./build/sa2recompile --dol orig/main.dol --rels orig/rel --names config/GSNE8P/names.txt --patches config/GSNE8P/patchpoints.txt --out build/gen_vita --vita
```

Compile the main program:

```bash
ls build/gen_vita/dol_*.cpp | SA2B_PLAY=1 xargs -P 8 -n 1 bash tools/vita/cc_dol_fs.sh
```

Compile the 94 modules (levels, bosses, menus...):

```bash
SA2B_PLAY=1 bash tools/vita/build_suprx.sh --all
```

Make the bubble's pictures from your disc, into `build/livearea/` (without `--disc orig/disc` you
get a plain picture of our own):

```bash
python3 tools/vita/mklivearea.py --disc orig/disc
```

Build the installable file:

```bash
docker run --rm --platform linux/amd64 -e SA2B_PLAY=1 -v "$PWD:/work" -w /work vitasdk/vitasdk:latest bash tools/vita/build_vita.sh
```

You now have `build/sa2b_vita_play.vpk` and 94 files in `build/vita_modules_play/suprx/`.

`SA2B_PLAY=1` makes the version for playing. Without it you get the developers' version, slower,
with its measuring tools.

## 2. Copy to the Vita

In VitaShell, press SELECT to connect the console by USB, then copy:

| From the computer | To the Vita |
|---|---|
| `build/sa2b_vita_play.vpk` | `ux0:downloads/` |
| the 94 `.suprx` files of `build/vita_modules_play/suprx/` | `ux0:data/sa2b/modules_play/` |
| your disc image, renamed `sa2b_usa.iso` | `ux0:data/sa2b/` |

Create the folders that do not exist. Eject the card on the computer before you press Circle on the
Vita.

On a Mac, this script copies the program and the modules, reads them back to check them, then ejects
the card. It also copies the disc image if it is in `disc/sa2b_usa.iso`:

```bash
SA2B_PLAY=1 SA2B_EJECT=1 bash tools/vita/deploy_usb.sh
```

It expects the card in `/Volumes/Untitled`; give another place at the end of the command.

## 3. Install and play

1. In VitaShell, open `ux0:downloads/` and press Cross on `sa2b_vita_play.vpk` to install it.
2. Start the new bubble. On the first launch, choose your controls:
   - **Modern PS Vita** (recommended): one button per action, camera on the right stick;
   - **Classic GameCube**: the original layout.
3. In the game, **SELECT + L** or **SELECT + R** opens the settings: picture, sound, controls, menu
   language (English or French). The button guide is there too.

Modern controls, in a level:

| Button | Sonic / Shadow | Knuckles / Rouge | Tails / Eggman |
|---|---|---|---|
| Cross | Jump, homing attack | Jump, glide | Jump, hover |
| Circle | Somersault, Spin Dash | Punches | Shoot |
| Square | Interact, pick up | Interact, pick up | Interact, pick up |
| Triangle | Special action | Sunglasses, special action | Special action |
| L | Bounce (in the air) | Drill dive | Close-range punch |
| R | Light Dash, near rings | Dig, dive | Laser aim |
| Right stick | Camera | Camera | Camera |

Menus always use the GameCube layout.

Your progress is in `ux0:data/sa2b/saves/MemoryCardA.raw`, a GameCube memory card image: copy it to
keep a backup. Settings are in `ux0:data/sa2b/config.ini`.

## Speed

The game aims for a steady 30 fps at 960x544.

It asks for 500 MHz, which the Vita only allows with a PSVshell profile. Without one it is meant to
run at 444 MHz. Metal Harbor, one of the heavy levels, stayed at 28-30 fps at that speed; the other
heavy levels were only measured at 500 MHz.

If a level slows down, choose the **Balanced** graphics preset (720x408) in the settings, then start
the game again.

## If something goes wrong

| What you see | What to do |
|---|---|
| Red screen, "GAME DISC IMAGE NOT FOUND" | The image must be exactly `ux0:data/sa2b/sa2b_usa.iso` |
| Red screen, "GAME DISC IMAGE UNREADABLE" | Copy the image again; it must be a plain `.iso` |
| Red screen, "NOT ENOUGH MEMORY" | Restart the Vita, then try again |
| The game closes at once, before any picture | Check that `ur0:data/libshacccg.suprx` is there |
| Red screen, "GAME MODULES MISSING" | Copy the 94 `.suprx` files of `build/vita_modules_play/suprx/` to `ux0:data/sa2b/modules_play/` |
| The game stops when a level or a menu loads | Check that the 94 modules are in `ux0:data/sa2b/modules_play/` |
| A setting causes trouble | Delete `ux0:data/sa2b/config.ini`: the game makes a new one. Saves are not touched |

START + SELECT leaves a red screen.

To report a problem, join `ux0:data/sa2b/boot_play.log` and say which level it was. Copy the file
before you start the game again: each launch erases it.

## Updating

Get the new sources and do steps 1 and 2 again, then install the new `.vpk` over the old one. Always
copy the modules and the program from the same build. Saves and settings stay.

The build scripts do not notice changes in header files (`.h`), so delete the old objects first:

```bash
rm -rf build/gen_vita build/vita_obj_play build/vita_modules_play
```
