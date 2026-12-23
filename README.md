# Sonic Adventure 2: Battle Recompiled — PS Vita

A native **PS Vita** port of **Sonic Adventure 2: Battle** (GameCube, USA) by **shishi09**, built on
[sonsegajp's static recompilation](https://github.com/sonsegajp/Sonic-Adventure-2-Battle-Recompiled).
The game's PowerPC code is translated to C++ ahead of time and compiled natively for the PS Vita —
no emulator.

**Nothing of the game is included: no `.vpk`, no game data, and no translated code.** Sharing a `.vpk`
would mean sharing SEGA's code. You build it yourself on your computer from your own USA disc image
(`GSNE8P`). Please do not post or ask for builds.

👉 **Easy way: [open the installer page](https://shishi09.github.io/Sonic-Adventure-2-Battle-Recompiled-PSVita/)** with Edge or Chrome on a computer. It makes the game from
your disc inside the browser and copies it to the Vita: nothing to install, and nothing is sent anywhere.
[Guide, English and French](docs/VITA_INSTALLER.md)

👉 By hand, with a terminal: [docs/VITA.md](docs/VITA.md)

## Highlights

- Story, levels, bosses, cutscenes, videos, menus, Chao World and 1-player Kart races
- 30 fps target at native 960x544, with a **Balanced** preset (720x408) for heavy scenes
- Two control layouts chosen on first launch: **Modern PS Vita** (camera on the right stick, one
  button per action) or **Classic GameCube**
- In-game settings menu (**SELECT + L** or **R**): video, audio, controls, English/French, button guide
- LiveArea bubble pictures generated from your own disc

<p>
  <img src="docs/vita_city_escape.png" width="49%" alt="City Escape on a PS Vita">
  <img src="docs/vita_city_escape_truck.png" width="49%" alt="The truck chase in City Escape">
</p>
<p>
  <img src="docs/vita_boss_f6t.png" width="49%" alt="The F-6t Big Foot boss">
  <img src="docs/vita_settings.png" width="49%" alt="The PS Vita settings menu (SELECT + L or R)">
</p>

![The controls tab of the settings menu](docs/vita_settings_controls.png)

*Screenshots taken on a real PS Vita (the green number is the frame rate).*

## What you need

- A PS Vita with HENkaku or h-encore, VitaShell, `ur0:data/libshacccg.suprx`, and about 1.6 GB free on `ux0:`
- Your own **USA** disc image (`GSNE8P`), `.iso` or `.rvz`
- A computer with **Edge or Chrome**, for the [installer page](docs/VITA_INSTALLER.md)
- Recommended: **PSVshell** (500 MHz)

To build by hand instead: a Mac with Apple Silicon or Linux, a plain `.iso`, Python 3, a recent LLVM and
Docker (about 20 minutes on a Mac). See **[docs/VITA.md](docs/VITA.md)**.

## Known issues (PS Vita)

- Only the USA version works; the European and Japanese ones do not.
- The 2-player modes (split screen) are not supported: the port handles one controller only. Kart
  races for one player work.
- The installer page was tested on a Windows PC with a real PS Vita; not yet on macOS or Linux with a real
  card, nor on a computer with 8 GB of memory or less. Safari does not work: use Edge or Chrome.
- The build by hand was tested on a Mac with Apple Silicon and on Linux (ARM, in a container); not yet on
  an x86 PC or on Windows.
- Without a PSVshell profile the console runs at 444 MHz: Metal Harbor stayed at 28-30 fps, the other
  heavy levels were only measured at 500 MHz. The **Balanced** preset (720x408) helps if a level slows
  down.
- Changing header files (`.h`) needs a clean build: see [Updating](docs/VITA.md#updating).

Report a problem with `ux0:data/sa2b/boot_play.log` and the level's name in the **Issues** tab.

## How it was made

The port was written with AI coding assistants (Anthropic's Claude Code, and Google's Gemini for
part of it). shishi09 directed the work, tested every change on a real PS Vita, and checked the logs
and measurements before keeping a fix.

---

<details>
<summary><strong>Upstream PC version README (by sonsegajp)</strong></summary>

# Sonic Adventure 2 Battle: Recompiled

A native PC version of **Sonic Adventure 2: Battle** (GameCube, USA), made by static recompilation:
the game's PowerPC code is translated to C++ ahead of time and runs natively, with its own runtime in
place of the console's hardware. No emulator.

**Nothing of the game is included: neither its data nor its code, translated or not.** You need your
own copy of the game (USA disc image, `GSNE8P`). The first time you press PLAY, the launcher builds
the game's code from your disc, on your computer, with the recompiler and a bundled compiler
([docs/SETUP.md](docs/SETUP.md)); the game reads everything else from the disc as it plays.

![The launcher](docs/launcher_main.png)

<p>
  <img src="docs/launcher_settings.png" width="49%" alt="Launcher settings">
  <img src="docs/launcher_coop.png" width="49%" alt="Launcher co-op">
</p>

The launcher is drawn with the game's own menu art, lights and message font, read from your disc.

## Features

- Story, stage select, Chao World, kart races, bosses, 2P battle and memory card saves
- Widescreen at any aspect ratio (16:9, 16:10, ultrawide, resizable windows), HUD kept at the edges
- Smooth motion on 120/144 Hz displays (in-between frames), the game itself at its 60 Hz
- **Online co-op**: play the story together, each on your own screen - your partner in your stage
  as the other side's character, shared rings and enemies, one treasure hunt and one boss for both,
  character colours, chat and name tags ([docs/COOP.md](docs/COOP.md))
- Original disc loading times by default (cutscenes are timed for them), or instant loading
- A launcher in the game's own style: drawn with the menu art, lights and font from your disc

## Playing

1. Download the latest release and unpack it in a folder of your own (not Program Files).
2. Run **SA2BLauncher.exe**, choose **CHOOSE DISC** and pick your disc image (`.iso`/`.gcm`).
3. **PLAY**. The first time, the **SETUP** page builds the game from your disc, once: about 10
   minutes with 8 processor threads, 20 or more with 4, and about 1 GB of free space while it works.
   It shows each step with its progress, and the whole build's with the time left; then the game
   starts.
4. **SETTINGS** for display, frame rate, volume and loading.

The launcher keeps itself up to date: when a newer release is out, **UPDATE** appears on its main
menu and installs it (from this page's releases - no account needed). Saves and settings stay.

Controls: a gamepad works directly. Keyboard: WASD stick, Space A, Shift B, F X, C Y, Enter START,
Q/E L/R, IJKL C-stick, arrows D-pad. F11 toggles full screen.

Saves go to `saves/MemoryCardA.raw` next to the program (a GameCube memory card image, the same
format as Dolphin's).

### Setup: building the game from your disc

| Step | What happens |
|---|---|
| 1. Checking your disc | The whole image's SHA-1, compared with the known dump (below) |
| 2. Extracting the game's program | `main.dol` and all 95 code modules, read from the image; the Chao World's PRS-compressed ones unpacked |
| 3. Recompiling it to C++ | The recompiler, built into the launcher, finds every function and translates the PowerPC code: about 270 MB of C++ |
| 4. Compiling the game | The bundled clang (LLVM 19.1.5) compiles it, one file per processor thread |
| 5. Linking the game | The bundled lld-link makes `sa2b_game.dll`, which `sa2b.exe` loads |

![The setup page](docs/launcher_setup.png)

The work files go to `%LOCALAPPDATA%\SA2BRecompiled\build` and are removed afterwards; the result is
`sa2b_game.dll` (about 290 MB) next to `sa2b.exe`, and `setup.log` says what happened. It runs
again only after an update of the program or when you choose another disc image. All the details
- the compiler and linker command lines, the freestanding module, how the runtime and the module
fit together - are in [docs/SETUP.md](docs/SETUP.md).

### Your disc image

The setup checks it, so you don't have to. It is made for the Redump dump of the USA disc:

| | |
|---|---|
| Size | 1,459,978,240 bytes |
| CRC32 | `024f4f8f` |
| MD5 | `9ef5fadf4b8756af820df997468a5a16` |
| SHA-1 | `f8cc51128df2a3b0da9d6f3a234c895a4cd7dc22` |

To check yours: `Get-FileHash -Algorithm SHA1 "<disc image>"` in PowerShell. An image that is not a
1:1 copy (trimmed, another dump tool) is accepted too when the game's program on it is identical
(SHA-1 of the extracted program: `e23d2e3b41d2b051b3360fb1b55f9af6a96d6c37`); another version of the
game (Europe, Japan) is not.

### Online co-op

**CO-OP** on the launcher (or **F1** in the game): host and send your partner the code, or join with
theirs. The host plays the story's character and the joiner the other side's (Sonic/Shadow,
Tails/Eggman, Knuckles/Rouge); the host drives the menus and cutscenes. Co-op has its own save
(`saves/coop`). In the game, **F1** opens the co-op menu (colours, name, Discord) and **T** the chat.
All of it: [docs/COOP.md](docs/COOP.md).

## Building from source (PC)

Windows, Visual Studio 2022 (clang-cl), CMake and Ninja, Python 3.

```
git clone --recursive https://github.com/sonsegajp/Sonic-Adventure-2-Battle-Recompiled
python tools/extract.py "<your disc image>"          # orig/: main.dol and the REL modules
build/windows-clang/sa2recompile.exe --dol orig/main.dol --rels orig/rel --names config/GSNE8P/names.txt --patches config/GSNE8P/patchpoints.txt --out build/gen
powershell -File tools/build.ps1                     # sa2b.exe, sa2b_game.dll and SA2BLauncher.exe
```

(`tools/build.ps1 -Target sa2recompile` first builds the recompiler.) The developer build compiles
`build/gen` into `sa2b_game.dll` itself (the `sa2b_game` target, with the same freestanding flags
the launcher's setup uses). Optionally, `python tools/launcher/mkicon.py --disc "<disc image>"`
gives the programs the game's own icon.

A release (`tools/package.ps1`) never contains `sa2b_game.dll`: it bundles `clang.exe` and
`lld-link.exe` from the official LLVM 19.1.5 release instead (put them in `build/llvm` first), and
the launcher builds the module on the player's computer.

How it works: [docs/PLAN.md](docs/PLAN.md). In short, `src/recompiler` finds every function in
`main.dol` and the 95 code modules and emits C++; `src/runtime` provides the console (CPU state,
interrupts, threads, DVD, audio DSP, memory card, video) and hands the game's GX command stream to
[Aurora](https://github.com/encounter/aurora) (WebGPU) for drawing.

</details>

## Credits and licences

- Upstream PC project: [sonsegajp/Sonic-Adventure-2-Battle-Recompiled](https://github.com/sonsegajp/Sonic-Adventure-2-Battle-Recompiled), under [PolyForm Noncommercial 1.0.0](LICENSE.md).
- PS Vita port: **shishi09**, under the same licence. It builds with [VitaSDK](https://vitasdk.org) and
  links [vitaGL](https://github.com/Rinnegatamante/vitaGL),
  [vitaShaRK](https://github.com/Rinnegatamante/vitaShaRK) and
  [math-neon](https://github.com/andrepuschmann/math-neon) (see each project for its licence).
  [VitaShell](https://github.com/TheOfficialFloW/VitaShell) and
  [PSVshell](https://github.com/Electry/PSVshell) are only used on the console.
- [Aurora](https://github.com/encounter/aurora) (MIT), with local changes in `patches/aurora`.
- SDL3, Dawn, libpng, zlib, xxHash: see `THIRD_PARTY_NOTICES.txt` in a release.
- [LLVM](https://llvm.org) 19.1.5's clang and lld (Apache 2.0 with LLVM Exceptions), bundled
  unchanged for the setup.
- The PC launcher's button lettering is rendered from Vipnagorgialla by Typodermic Fonts (words as
  images; the font itself is not included).

Sonic Adventure 2: Battle is © SEGA. This project is not affiliated with or endorsed by SEGA or
Nintendo. Please buy the game.
