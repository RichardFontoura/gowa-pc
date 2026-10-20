# God of War: Ascension for PC

A native Linux port of **God of War: Ascension** (PlayStation 3, BCUS98232), built by static
recompilation with [ps3recomp](https://github.com/sp00nznet/ps3recomp).

The game's PPU and SPU machine code is translated ahead of time into C/C++ and compiled together with
a runtime that reimplements the PS3 hardware and firmware libraries: LV2 system calls, SPURS, GCM,
the RSX graphics chip (on Vulkan), audio, video decoding, input and file systems. There is no
emulator and no interpreter in the main path. This repository holds the game-specific part of the
port: the pipeline that turns your dump into a native executable, the PC entry point, input, settings,
the in-game menu and the launcher.

> [!IMPORTANT]
> **You must own an original copy of the game.** This repository contains no part of God of War:
> Ascension: no executables, assets, translated code or game license keys, and it does not download
> them. The port only works with files you dump yourself from a copy you legally own: the BCUS98232
> Blu-ray disc and the 1.12 update obtained for it. Everything is generated locally from those files
> and must stay on your machine.
>
> - Do not share the game files, the generated executable, the translated code (`out/`,
>   `recompiled/`, `spu/`) or anything else produced from the game. They are derived from copyrighted
>   material.
> - Requests for game files, keys or ready-made builds are not answered and are removed from the issues
>   and the [Discord](https://discord.gg/HCHyR3GYWm).
> - This project does not help to run pirated copies and is not a way to play the game without buying
>   it.
>
> This project is not affiliated with or endorsed by Sony Interactive Entertainment or Santa Monica
> Studio. God of War is a trademark of Sony Interactive Entertainment.

## Status

**Work in progress, not playable yet.** The port boots, runs the menus and starts a new game, but the
first level runs far too slowly to play.

- Opening video, title screen, 3D menus, profile selection and the Single Player menu.
- A new game loads the first level, plays the opening cinematic in the engine and reaches player
  control: the first tutorials ("Dodge", "Attacks") respond to input.
- Performance (measured under Xvfb): 3D menu ~10 FPS, opening video ~28 FPS, new-game cinematic
  ~30 FPS, first level ~3 FPS. The current bottlenecks are SPU jobs (EDGE geometry) and the RSX
  thread.

**Known issues**
- The first level is not playable at its current frame rate.
- Rare SPURS kernel hangs when the kernel runs workloads on parallel threads (about 1 in 7 runs).
- Physical controllers are untested; keyboard and mouse are.
- No upscaling or adjustable internal resolution.
- Saving on exit is not guaranteed.

## What works

- **Static recompilation pipeline:** reads the disc image and the 1.12 update dumped from your own
  copy, accepts a user-supplied ELF and translates its PPU and SPU code, including the WWS
  job modules and the SPU code the game generates at run time.
- **Graphics:** the ps3recomp RSX backend on Vulkan, with a persistent shader cache and optional
  background shader compilation.
- **Input:** keyboard, mouse and SDL2 gamepads at the same time on port 0, with two remappable keys per
  PS3 button.
- **Launcher** (Tk): game status and save backups, display mode and window size, VSync, FPS counter,
  MangoHud and GameMode, controls, diagnostics switches and a live log with per-run history.
- **In-game menu** (Dear ImGui) and an FPS counter overlay.

## Requirements

- Linux x86-64 and a GPU with a Vulkan driver.
- clang, CMake, Ninja, 7-Zip, Vulkan headers, SDL2, FFmpeg and Python 3 with Tk.
- A legally owned copy of the game: an ISO dumped from your own BCUS98232 disc (version 1.00) and
  the PKG of the 1.12 update, plus a legally prepared ELF of the actual 1.12 game executable.
  Nothing is downloaded and no game file is provided.

**Build notes**
- The translated SPU code is compiled with `-march=x86-64-v3` (AVX2/FMA) by default. On a CPU without
  AVX2, configure with `-DPORT_SPU_MARCH=x86-64-v2`.
- The translated PPU sources are very large, so compiling them takes a lot of memory per job. Pick the
  number of parallel jobs to fit your RAM (`BUILD_JOBS` for `scripts/build.sh`, 6 by default;
  `-j` for `cmake --build`); fewer jobs use less memory but take longer.

## Building

### 1. Get the sources

> [!IMPORTANT]
> This port does **not** build against upstream ps3recomp. It needs the **`gowa-fixes` branch** of
> the fork [RichardFontoura/ps3recomp](https://github.com/RichardFontoura/ps3recomp/tree/gowa-fixes),
> which carries the runtime, SPURS, GCM/RSX/Vulkan, SPU and lifter fixes this game depends on.
> The fork's default branch (`master`) and upstream `sp00nznet/ps3recomp` do not have these fixes:
> always pass `--branch gowa-fixes` when cloning.

Clone this repository and the fork, on `gowa-fixes`. They do not need to sit side by side:

```bash
git clone https://github.com/RichardFontoura/gowa-pc.git
git clone --branch gowa-fixes https://github.com/RichardFontoura/ps3recomp.git
git -C ps3recomp branch --show-current   # must print: gowa-fixes
```

When you update this repository, update the fork too, since both move together:

```bash
git -C gowa-pc pull
git -C ps3recomp pull   # still on gowa-fixes
```

Then create a Python environment with the ps3recomp tool requirements. It can live anywhere:

```bash
python3 -m venv ~/.venvs/gowa
~/.venvs/gowa/bin/pip install -r ps3recomp/requirements.txt ninja
```

### 2. Configure the paths

The game files never go inside this repository. They live in a folder of your choice, and the
build, the scripts and the launcher find them, and the ps3recomp fork, through environment variables:

| Variable | Points to | Required by |
|---|---|---|
| `PS3RECOMP_DIR` | the ps3recomp checkout on `gowa-fixes` | CMake, scripts, launcher |
| `GOWA_GAME_DIR` | the folder with the extracted game and the decrypted ELFs (step 3) | CMake, scripts, launcher |
| `GOWA_PYTHON` | the Python of the environment above | scripts, launcher |
| `GOWA_DUMPS` | optional: folder searched for the ISO and the PKG | `extract_disc.sh`, `extract_update.sh` |
| `GOWA_TK_DIR` | optional: Tk 8.6 library folder for a Python without Tk | launcher |

Keep your values in `gowa-env.sh` at the root of this repository. Git ignores it; copy the
template and fill it in:

```bash
cd gowa-pc
cp gowa-env.example.sh gowa-env.sh
$EDITOR gowa-env.sh
. ./gowa-env.sh          # bash/zsh; fish: source gowa-env.sh
```

Load it in every new shell (or from your shell's startup file). CMake reads `PS3RECOMP_DIR` and
`GOWA_GAME_DIR` from the environment unless they are passed with `-D`, and stops at configure time
with a clear message when one is missing or points to a folder that does not exist. The scripts stop
the same way.

### 3. Prepare the game files

`GOWA_GAME_DIR` must end up with this layout:

```
$GOWA_GAME_DIR/
├── disc/              the disc image extracted (contains PS3_GAME/)
├── update/            the 1.12 update package extracted (PARAM.SFO, USRDIR/...)
├── GOWA.update.ELF    decrypted 1.12 game executable (USRDIR/GOWA.SELF)
├── EBOOT.ELF          link to GOWA.update.ELF: the input of the translation
├── analysis/          written by scripts/analyze.sh
└── hdd0/, hdd1/       virtual HDDs, written by scripts/run.sh
```

Extract the dumps with the scripts of this repository:

```bash
mkdir -p "$GOWA_GAME_DIR"
scripts/extract_update.sh /path/to/patch-1.12.pkg   # -> $GOWA_GAME_DIR/update
scripts/extract_disc.sh /path/to/disc.iso           # -> $GOWA_GAME_DIR/disc (refuses incomplete ISOs)
```

Instead of passing the paths, you can set `GOWA_DUMPS` to a folder that holds the ISO and the PKG.

Supply a legally prepared ELF of the actual 1.12 game executable as `$GOWA_GAME_DIR/GOWA.update.ELF`,
then create the input link used by the pipeline:

```bash
ln -s GOWA.update.ELF "$GOWA_GAME_DIR/EBOOT.ELF"
```

With the 1.12 update, `USRDIR/EBOOT.BIN` is only a small loader that starts `GOWA.SELF`, the real
game executable. The supplied ELF must correspond to that game executable, not the loader.
The `GOWA.update.ELF` filename also lets the runner select the update's boot path automatically.
The current source tree does not include a decryption tool or decryption constants. Keep the ELF
and all generated files local.

**With a local workbench.** If you keep the dumps in a workbench folder next to its own
`extract_game.sh` (it lives outside this repository, beside `dump/`, `game/` and `tools/`), that one
script does the whole step: it takes the single ISO and the optional PKG from `dump/` (or the paths
given as arguments), extracts them into `game/`, decrypts the executables with the workbench's local
tools, links `EBOOT.ELF` and prints sizes, SHA-1 and the tree of `game/`. Point `GOWA_GAME_DIR` at
that `game/` folder.

```bash
./extract_game.sh                 # dump/ -> game/; refuses to overwrite an existing extraction
./extract_game.sh --check         # compares game/ with what the dumps produce, without extracting
./extract_game.sh --force         # redo disc/, update/ and the ELFs (analysis/ and hdd*/ stay)
./extract_game.sh --help
```

### 4. Translate and build

From the root of this repository, with `gowa-env.sh` loaded:

```bash
scripts/analyze.sh       # imports, ELF header, SPU images and the WWS job policy module -> $GOWA_GAME_DIR/analysis/
scripts/lift.sh          # PPU -> out/, recompiled/
python3 scripts/extract_jobmods_elf.py "$GOWA_GAME_DIR/EBOOT.ELF" --out "$GOWA_GAME_DIR/analysis/jobmods"
scripts/lift_spu.sh      # SPU images and the WWS policy module -> spu/
python3 "$PS3RECOMP_DIR/tools/lift_jobmods.py" --jobmods "$GOWA_GAME_DIR/analysis/jobmods" \
    --out spu --register spu/jobmods_register.c
scripts/build.sh         # linux-vulkan preset by default (also linux-vulkan-debug, linux-null)
```

`scripts/build.sh` runs `cmake --preset linux-vulkan` and `cmake --build --preset linux-vulkan`.
The same from scratch, by hand:

```bash
cmake --preset linux-vulkan                # or: -DPS3RECOMP_DIR=... -DGOWA_GAME_DIR=...
cmake --build --preset linux-vulkan -j6
```

Incremental builds afterwards: `cmake --build build/linux-vulkan -j<jobs>`, with a job count that
fits your RAM.

**Optional: position-independent SPU fragments.** Some jobs copy SPU code to local-store addresses
chosen at run time. Without translated fragments the SPU interpreter runs that code, much more slowly.
To translate them, run the game once with `SPU_PIC_CAPTURE=<file>`, then
`python3 scripts/lift_spu_fragments.py <file> --overlay 210` and build again.
`scripts/spu_fragments.json` lists 42 EDGE code fragments by address in the 1.12 executable. With
`--fragments scripts/spu_fragments.json` each one is translated as its own region; add
`--no-clusters` to translate only those, with the capture files just seeding them:
`python3 scripts/lift_spu_fragments.py --fragments scripts/spu_fragments.json --no-clusters <files>`.
A fragment translated on its own also matches where a copy holds only that fragment.

Nothing derived from the game enters git. The game files, the decrypted ELFs and `analysis/` stay in
`GOWA_GAME_DIR`, outside the repository. Inside it, git ignores `out/` and `recompiled/` (translated
PPU), `spu/` (translated SPU), `build/`, `gamedata/` (saves), `scratch/` (temporary files) and
`gowa-env.sh`.

## Playing

```bash
scripts/launcher.sh          # settings and the Play button
scripts/launcher.sh --play   # start straight away with the saved settings
scripts/run.sh               # diagnostic entry point (ignores the launcher settings)
```

The launcher needs Tk in the Python it runs with (`GOWA_PYTHON`, or `python3` from `PATH`). If that
Python has no Tk, `GOWA_TK_DIR` can point to an unpacked Tk 8.6 library folder (with `libtk8.6.so`
and `tk8.6/`).

Settings live in `${XDG_CONFIG_HOME:-~/.config}/gowa-pc/` (`GOWA_CONFIG_DIR` changes the folder):

| File | Contents |
|---|---|
| `settings.json` | launcher settings (schema 2; schema 1 is migrated on load) |
| `game.ini` | options shared with the in-game menu (`key=value`); the game gets its path in `GOWA_GAME_INI` |
| `last_run.log` | timestamped log of the last run started with Play |
| `logs/<UTC>-<id>/` | per-run history: raw output, JSONL events, metadata and an exit summary |
| `savedata_backups/` | save copies made before every run (the 10 most recent) |
| `frames.csv` | frame times, when enabled under Diagnostics |

### Launcher

- **Game:** installation status of the executable and of the files in `GOWA_GAME_DIR`, save backup and
  restore (`gamedata/dev_hdd0/home/00000001/savedata`, inside this repository).
  Saves are copied before every run; a failed backup is logged and does not block the game. Restoring
  requires the game to be closed, asks for confirmation and backs up the current saves first.
  The same page picks the game language (the languages whose archives are on the disc, the update or
  an enabled mod; this dump's disc has English and Russian), the confirm button and the mods. A mod is
  a folder that mirrors `USRDIR` and/or a `mod.json` with recipes for files inside the `.PSARC`
  archives; the launcher builds the patched archives from your own files into
  `~/.config/gowa-pc/mods-generated/`. Included: **Pular intro** (skips the opening screens). Your
  mods go in `~/.config/gowa-pc/mods/`. Switches: `PS3_SYS_LANG`, `PS3_ENTER_BUTTON`, `PS3_MODS`.
- **Graphics:** display mode (windowed, borderless, fullscreen), window size (1280×720, 1600×900,
  1920×1080 or the monitor), VSync and the FPS counter (corner, scale, opacity and items), all stored
  in `game.ini`. MangoHud and GameMode prefix the command and are disabled when not installed.
- **Controls:** two keys per button, capture on click (key or mouse button), duplicate-key warning
  and a reset button.
- **Diagnostics:** `RSX_FRAME_CSV`, `RSX_VK_TEXTURE_COMPUTE`, `RSX_VK_RAW_TEXTURES`,
  `RSX_TEX_HASH_FULL`, `VDEC_PERF`, `SPURS_KERN_THREADS`, `SPURS_KERN_PARALLEL` and `GCM_FLIP_MIN_MS`.
  Only values that differ from the `scripts/run.sh` defaults are exported; a variable already set in
  the terminal wins. Without one, `run.sh` picks `SPURS_KERN_THREADS` from the CPU: logical CPUs minus
  6, between 1 and 6.
- **Log:** the last 6000 lines with errors and gaps highlighted, counters, copy, clear and open
  folder. Clearing the view never deletes the per-run history.

### In game

**Insert** (or **R3 + L2** on a controller) opens the PC menu and **F10** toggles the FPS counter.
Both keys are reserved and cannot be remapped.

| PS3 button | Key 1 | Key 2 |
|---|---|---|
| Cross | Space | K |
| Square | Left mouse | J |
| Triangle | Right mouse | I |
| Circle | F | L |
| L1 / R1 | Left Shift / E | — |
| L2 / R2 | Q / R | — |
| L3 / R3 | Left Ctrl / Middle mouse | — / C |
| Start / Select | Escape / Tab | Enter / — |
| D-pad ↑ → ↓ ← | 1 / 2 / 3 / 4 | — |
| Evade (while held, WASD becomes the right stick) | Left Alt | — |

WASD is the left stick and the arrow keys the right stick. Keyboard, mouse and the first SDL gamepad
share port 0, and losing window focus releases all input. Remapping takes effect on the next run.

### Measuring

- **A/B in one run:** `PS3_AB=<switch>[,<switch>...]` (or `all`) alternates phases of `PS3_AB_SEC`
  seconds (10) with the switches on (A) and off (B); the `[AB]` lines of the log give each phase's
  guest frame rate and, after each pair, the means of A and B and the paired difference. Switches:
  `regcache`, `inline-mem`, `vertex-cache`, `vertex-threads`, `pic-rejoin`, `pm-stub`. Example:
  `PS3_AB=vertex-cache,vertex-threads PS3_AB_SEC=15 scripts/run.sh`.
- **Scripted runs into gameplay:** `tests/scene_bench.py` drives the menu and the first level with
  timed keys (gameplay from about 645 s). The skip-intro mod shortens that:
  `python3 launcher/game_options.py mods skip-intro` builds it and prints the `PS3_MODS` value, which
  goes to the harness as `--env PS3_MODS=...`; the key times then have to move earlier. `PAD_SCRIPT`
  (`<seconds>:<buttons>,...`, buttons as `CELL_PAD_CTRL_*`, e.g. CROSS `0x4000`) presses pad buttons
  at fixed times without a window manager.
- **Optimizations and the switch that turns each off:** register-cached SPU code `SPU_REGCACHE=0`
  (build: `-DPORT_SPU_REGCACHE=OFF`); dispatch inside the SPU twins `SPU_IBF=0`; SPU float mode
  `SPU_FAST_FP=0`; inline PPU memory access `PPU_INLINE_MEM=0` (build:
  `-DPORT_PPU_INLINE_MEM=OFF`); interpreter rejoining lifted fragments `SPU_PIC_REJOIN=0`; native PM
  context stub `SPU_PM_STUB=0`; SPURS kernel tempArea `SPURS_TEMPAREA=0`; WAIT_SIGNAL poll
  `SPU_WAITSIG_POLL_MS=1000` (old behaviour); vertex cache `RSX_ENGINE_VERTEX_CACHE=0`
  (`RSX_ENGINE_VERTEX_CACHE_STATS=1` prints its counters); vertex worker threads
  `RSX_ENGINE_VERTEX_THREADS=0`; sRGB output `RSX_ENGINE_SRGB=0`; texture gamma
  `RSX_ENGINE_TEX_GAMMA=0`; EXP_TEX `RSX_ENGINE_EXP_TEX=0`; perspective-correct texture coordinates
  `RSX_ENGINE_PERSP_CORR=0`; shadow compare `RSX_ENGINE_SHADOW=0`; TEX8/TEX9 fragment inputs
  `RSX_ENGINE_TC89=0`; the fragment-by-fragment PIC lifts `SPU_PIC_FRAGMENTS=0`. The PPU `-march` is
  `-DPORT_PPU_MARCH=` (empty for the compiler default).

## How it works

| Part | Where | What it does |
|---|---|---|
| Pipeline | `scripts/` | Extracts the dumps, decrypts the executables, analyses the ELF and drives the PPU/SPU lifters |
| Translated code | `recompiled/`, `spu/` (generated) | The game's PPU functions and SPU programs as C/C++ |
| Runtime | [ps3recomp](https://github.com/RichardFontoura/ps3recomp) (`gowa-fixes`) | LV2 syscalls, HLE firmware libraries (SPURS, GCM, audio, video, file systems), SPU runtime and the RSX Vulkan backend |
| Entry point | `main.cpp`, `stubs.cpp` | Reserves guest memory, sets up the virtual file system, starts the runtime and the frame clock, and boots the game |
| PC layer | `pc/` | SDL2 input mapping (`input.cpp`), `game.ini` settings (`game_ini.cpp`) and the ImGui menu and FPS overlay (`overlay.cpp`) |
| Launcher | `launcher/` | Tk launcher: settings, controls, save backups, diagnostics and run logs |
| Tests | `tests/`, `scripts/test_pc.sh` | Input, settings and launcher unit tests that need no game assets, plus window smoke tests and benchmarks |

## Contributing

Bug reports, investigations and pull requests are welcome. Contributions reach `main` only through pull
requests from forks; direct pushes are blocked.

1. Fork the repository and create a branch in your fork.
2. Commit your change there and open a pull request against `main`.
3. A maintainer reviews it; once approved and with every conversation resolved, it is squashed into
   `main`. Pushing new commits after a review asks for a new review.

- **Report issues** with the log of the failing run (`last_run.log` or the folder under `logs/`), the
  build preset, your GPU and driver, and what was on screen.
- **Put fixes where they belong.** Hardware, syscall and firmware library behavior goes into the
  ps3recomp runtime (`gowa-fixes` branch); permanent fixes to translated code go into the lifters, never
  into generated files. This repository is for what is specific to this game and to the PC.
- **Do not skip work or hide failures**: no skipped jobs or draws, forced success codes, or sleeps and
  retries that mask a synchronisation bug. Preserve the game's logic, jobs and effects.
- **Document every function you add** with a comment that explains what it does, its parameters and
  any side effects.
- **Run the tests** that need no game assets before opening a pull request:
  ```bash
  scripts/test_pc.sh
  python3 -m unittest discover -s tests -p 'test_launcher*.py'
  ```
  With `GOWA_UI_TEST=1` and `xvfb-run` the launcher tests also exercise the Tk pages.
- **Measure performance changes** on the same scene and settings, separating warm-up from steady state,
  and report FPS, frame times and the sample length. Menus and videos are not a substitute for gameplay.
- **Never commit game files**: executables, assets, keys or anything generated from them.

## Credits

- **sp00nznet** and the ps3recomp contributors:
  [ps3recomp](https://github.com/sp00nznet/ps3recomp), the static recompilation toolkit and runtime
  this port is built on.
- [gow3_pc](https://github.com/FelipePrado0/gow3_pc): the default input layout this port follows.

Also used: [SDL2](https://github.com/libsdl-org/SDL), [FFmpeg](https://ffmpeg.org),
[Dear ImGui](https://github.com/ocornut/imgui), [Vulkan](https://www.vulkan.org),
[PyCryptodome](https://www.pycryptodome.org), [Capstone](https://www.capstone-engine.org) and
[Tk](https://www.tcl.tk). Third-party components keep their own licenses.

## License

Original GoWA-PC contributions are licensed under GNU GPL v2 or later ([LICENSE](LICENSE)).
Third-party code retains its original license and copyright notices; this grant does not relicense
third-party portions. See [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) for the ps3recomp templates,
Dear ImGui, bundled fonts/stb components, and the provenance of the historical decryption tools.
