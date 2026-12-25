# NAOMI Recomp Base

The common base of the Sega NAOMI static recompilations by Pocket_lucho with Claude (Virtua NBA,
and next The House of the Dead 2). A game's repository includes this folder as `base/` and adds
only what belongs to the game.

What the base provides:

* **Runtime** (`core/vnba`, `core/hw/sh4/aot`, `runtime/`): the emulated NAOMI board (SH-4 for
  what is not precompiled, memory, PowerVR2 renderer for OpenGL 4.3, Vulkan 1.3 and Direct3D 11 (Windows), AICA sound with
  its ARM7, Maple/JVS, cartridge and BIOS loader, EEPROM), the executor of the recompiled blocks and
  the BIOS-free boot snapshot.
* **Code generator** (`core/vnba/gen`): turns the game's program into C++ blocks on the player's PC
  (the program runs it when started with `VNBA_GENERATE`); `vnba_gen_version.h` is its version,
  stamped into every game module.
* **Program** (`program/`): window, presentation (aspect, widescreen, FXAA), audio, keyboard and
  gamepad with remapping, settings file, save states, cheats, menus (`core/ui/vnba`), online play
  for two (lockstep, UDP 19713) and the updater (GitHub releases).
* **Builder templates** (`builder/`): the scripts that build the game module from the player's
  ROM (Windows: llvm-mingw, downloaded once; Linux: g++/clang++ or a portable Zig).
* **Packaging** (`tools/package_windows.sh`, `tools/package_linux.sh`) and test tools
  (`tools/sh4_fuzz`, `tools/arm7_fuzz` against Flycast's interpreters in `tools/flycast_ref`,
  `tools/host/lr_headless.cpp`, `tools/make_test_gen.sh`).

Nothing derived from any game is part of the base.

## A game's folder

```
<game>/
  game.env        names: GAME_ID, GAME_TITLE, GAME_EXE, GAME_PKG, GAME_LAUNCHER, GAME_ROM_ZIP,
                  GAME_BIOS_ZIP, GAME_REPO (owner/name on GitHub, for the updater),
                  GAME_TITLES ("id:zip id:zip", several games in one program; optional;
                  "id:a.zip,b.zip" = either name, "id:folder/" = a Dreamcast disc in that folder)
  game/game.cpp   the game's profile: vnba::game::profile() (see core/vnba/game/vnba_game.h)
  seeds.txt       code entry points that guide the generator (addresses only);
                  seeds_<id>.txt per title when GAME_TITLES is set
  res/game.rc     Windows icon and version information (optional)
  game.cmake      included by the program's build (optional): a board with its own engine
  package.sh      sourced while a package is made (optional): other folders, builder/sdk_<id>
  docs/           LEEME.txt, README.txt, LEEME-linux.txt, README-linux.txt (copied into the packages)
```

The profile (`core/vnba/game/vnba_game.h`) tells the base everything that differs between games:
names, menu title / colors / background, ROM sets (MAME names and CRCs), BIOS files and the zip they
come in, the game's entry point and program area (games without a NAOMI ROM header give them here),
the BIOS ranges the game still reads after its entry point, the I/O board inputs, light guns
(reported as analog channels; the program aims them with the mouse or the right stick and draws a
crosshair), built-in cheats, the game's own options (Settings > Options, read with
`vnba::game::option(i)`), a per-frame hook (`frameTick`, on the emulation thread) and the optional
widescreen patches (`applyPatches`, `runHook`).

Optional trailing fields:

* `titles` / `titleCount` / `titleSubtitle`: several games in one program (Virtua Tennis 1 and 2).
  Left/right in the launcher switches the title; the choice is saved (cfg `title`, or env `VNBA_TITLE`)
  and the program restarts itself. Each title has its own game module (`<id>_game.dll` /
  `lib<id>_game.so`), boot snapshot and save-state slot; the builder generates every title whose ROM
  zip is present.
* `board` / `boardKey`: the ROM board. `M2` (plain), `M2Crypt` (315-5881 decryption of PIO reads,
  `core/vnba/naomi/vnba_5881.cpp`), `M1` (the M1 decompressor on DMA, as MAME's naomim1) or
  `Atomiswave` (Sammy's board, `core/vnba/naomi/vnba_atomiswave.cpp`: 16 MB of RAM, a 128 KB flash
  BIOS whose upper half keeps the board settings (`.nvmem2`), the encrypted cartridge (8-bit key),
  two Sega controllers on Maple buses A/B instead of the JVS I/O board, coins at 0x00600280).
  ROM files can be loaded word-interleaved (`RomLoad::InterleavedWord`) or copied from another
  offset (`RomLoad::Copy`).
* `Board::Dreamcast` with `discFolder`, `discProduct` and `dreamcast(DreamcastSettings&)`: a game for the
  console, from the player's `.chd` / `.gdi` (`core/vnba/dc/`): the disc (`vnba_disc.cpp`), the console's BIOS
  calls (`vnba_dc.cpp`: GD-ROM, CD audio, flash, system information; no BIOS file, no boot snapshot) and the
  Maple bus (`vnba_dc_maple.cpp`: a controller with a memory card). The flash (`data/dc_nvmem.bin`) and the
  memory card (`data/<product>_vmu_save_A1.bin`) have Flycast's names and formats, so older saves work.
  The console's font is not included (games that draw text with the BIOS font show blanks). `VNBA_GD_LOG=1`
  prints the disc requests.
* `controls` / `controlCount` / `analogSticks`: the game's own list for Settings > Controls (instead of four
  buttons, START, coin...), and sticks and triggers given to the game as analog values.
* `boardName`, `hidden` (`HideOnline`, `HideRegion`, `HideSmooth2d`, `HideDsp`), `romZipAlt`.
* `wideNow`: for games whose patches fit a 16:9 view into the 640 pixels (anamorphic) instead of the renderer
  drawing more at the sides: the picture is stretched to 16:9 while it returns true and shown 4:3 otherwise.
* `machine` (`core/vnba/game/vnba_machine.h`): a board with an engine of its own in the game's repository. The
  program drives it with the libretro calls it uses for the runtime, so the window, menus, controls, save
  states, graphics options and updater are the same. It can draw with OpenGL (the program's framebuffer),
  Vulkan and Direct3D 11 (on the program's device). With `VNBA_GENERATE` it writes `aot_gen_*.cpp`, which the
  builder compiles with `builder/sdk_<id>` (its headers and its `.cpp` part of the module) instead of `sdk/`.
* `codeSegment` / `fpscrDefault`: the segment the game's code runs in (Dolphin Blue: P1,
  0x80000000) and its FPSCR (Dolphin Blue: RM=0, 0x00040000); the generator emits each block for
  that segment and decodes with that FPSCR (defaults: P0 and 0x00040001). With a wrong
  FPSCR no block matches and the whole game runs on the interpreter: look at the counts of `VNBA_AOT_STATS=1`.
* `rttToVram`: write each render to texture back to VRAM in the format the game asked for (GL,
  Vulkan and D3D11). Needed when the game reads it back as a texture through a path the GPU cache
  misses (Virtua Tennis' attract blur with threaded rendering).

Games can also hook the TA: `vnba_sprite_hook` (per sprite, may keep it unsqueezed in widescreen) and
`vnba_ta_frame_hook` (start/end of each list parse). `VNBA_SYNC_RENDER=1` forces non-threaded
rendering for tests; `VNBA_TEST_PRESS="frame:hexmask:frames,..."` presses controls (bit = `Control::input`).

Games so far: Virtua NBA (`vnba/` in its repository), The House of the Dead 2 (`hotd2/`, light
guns, its own BIOS, no ROM header) and Virtua Tennis 1 + 2 (`vt/`, two titles, M2 encrypted and M1
boards) and Dolphin Blue (`dblue/`, Atomiswave) and Star Wars Racer (`swr/`, two titles: the
arcade, a Sega Hikaru `machine`, and Episode I Racer for Dreamcast). Online play is offered only for games without light guns (the
gun positions are not exchanged yet).

## Rendering

OpenGL 4.3, Vulkan 1.3 or Direct3D 11 (Windows, feature level 11_0: `core/vnba/render/vnba_d3d11.cpp`, HLSL compiled
at start with the system's d3dcompiler_47.dll; presentation in `program/d3d_present.cpp`), all with the same
features. A graphics option that cannot start falls back to OpenGL and writes why to `data/graphics.log`.
The HLSL can be checked on Linux with glslang's HLSL front end (`glslangValidator -D -V -S frag -e <entry>`). Native depth interpolation is on by default
(cfg `native_depth`): the GPU interpolates in perspective, which avoids the texture glitches Intel GPUs
showed on HOTD2's floors. "Accurate transparency" (cfg `per_pixel`) sorts translucent fragments per
pixel; off, translucent polygons are sorted far to near and blended in one pass, much lighter on slow
GPUs. On first play the program measures 480 frames and, below 45 FPS, turns per-pixel sorting off and
lowers the internal resolution (1.5x, then 1x; cfg `auto_quality` keeps the step).

## Building

```bash
# the program, for development (Linux)
cmake -S base/program -B build -G Ninja -DNAOMI_GAME_DIR=$PWD/<game> -DCMAKE_BUILD_TYPE=Release
ninja -C build                       # -> build/<GAME_EXE>

# the release packages (program + builder, no game code)
LLVM_MINGW=/path/to/llvm-mingw-20251104-ucrt-ubuntu-22.04-x86_64 base/tools/package_windows.sh <game> dist
base/tools/package_linux.sh <game> dist   # -> dist/<GAME_PKG>-win64.zip, dist/<GAME_PKG>-linux-x64.tar.gz

# the runtime as a libretro core, for the test host
cmake -S base/runtime -B build-runtime -DNAOMI_GAME_DIR=$PWD/<game> && cmake --build build-runtime
```

`VNBA_VERSION=<tag>` builds the release tag into the program; the updater compares it with the
game's latest GitHub release and downloads the package named `<GAME_PKG>-win64.zip` or
`<GAME_PKG>-linux-x64.tar.gz` (keep these names stable between releases).

Submodules: SDL, Vulkan-Headers, VulkanMemoryAllocator and libchdr (for its zlib) under `core/deps`;
clone with `--recursive`.

## Origin and license

The project started as a fork of [Flycast](https://github.com/flyinghead/flycast) (see
`README.flycast.md`). Of Flycast the base keeps its SH-4 opcode table, some headers, and its
interpreters as the fuzzers' reference. GNU GPL v2 (`LICENSE`). Menu fonts: Orbitron and Rajdhani,
SIL Open Font License 1.1 (`core/ui/vnba/fonts`).
