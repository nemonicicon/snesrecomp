# snesrecomp for the Nintendo 64

Work in progress: SNES games as native N64 ports built from snesrecomp's static recompilation. All of a game's 65816
code is compiled ahead of time (no interpreter on the cartridge), the picture is drawn by the RDP from the game's own
tile maps, sprites and palettes, and the sound comes from the game's own sound driver recompiled from SPC700 code, with
the S-DSP on the RSP. Builds use [libdragon](https://github.com/DragonMinded/libdragon) and need the 8 MB Expansion Pak.

Status: Zombies Ate My Neighbors plays on hardware with sound; Star Fox (Rev 2, Super FX) reaches gameplay. Neither is
complete. The design and its gates are in [docs/PIPELINE.md](docs/PIPELINE.md); the bsnes reference harness and the
first comparison against it are in [docs/REFERENCE.md](docs/REFERENCE.md).

## Layout

| Path | What it is |
|---|---|
| `runtime/` | The shared native runtime: the compiled-code call ABI without an interpreter (a missing compiled body stops with its address), coroutines for game threads, the PPU state and the RDP draw list, the APU/S-DSP (RSP microcode `rsp_sdsp.S`), the PC harness (`pc_main.c`) and the N64 main loop (`n64_main.c`), the prelude force-included into generated code (`native_gen_prelude.h`). |
| `passes/` | Passes over the generator's output for the N64 target: `strip_cycles.py`, `shrink_gen.py` (shared return blocks and prologues), `regs_local.py` (65816 registers, flags and widths in C locals; shared call/return helpers; refuses any shape it cannot keep exact). |
| `spc/` | The SPC700 sound-driver recompiler (driver code found from the ARAM the game uploads; C out). |
| `ports/zamn/`, `ports/starfox/` | Per-game hardware layer and frame scheduler (to be merged into one runtime), build files, game-specific recipe scans, routes. `ports/starfox/gsu/` translates the game's Super FX (GSU) program to C. |
| `tools/` | Disassembly, poll-loop and code-pointer scans, state/picture comparison helpers. |
| `../tools/n64/` | The bsnes reference run and the comparison of the native harness against it. |
| `../tools/snesref/` | snesrecomp's libretro reference frontend, extended with the event hash log, executed-address traces and frame-point dumps. |

## What is never committed

Nothing derived from a ROM: no ROM images, no generated C, no compiled objects, no built N64 ROMs (they carry the SNES
ROM in their filesystem), no recorded ARAM or Super FX tasks. Every tool takes the ROM from `SNES_ROM` (or an argument)
and refuses to run without it; use your own dumps.

## Building (outline)

1. A game project checkout (`GAME_PROJECT`) with its recipe (`recomp_native/`) and generated C (`src/gen_native/`):
   `ports/<game>/regen.sh`.
2. PC harness: `make` in `ports/<game>/` (MinGW gcc), e.g. `starfox_native.exe --rom <dump> --frames N --script
   <route> --hash-log`.
3. N64: `N64_INST=<libdragon toolchain> SNES_ROM=<dump> make -f Makefile.n64` in `ports/<game>/`.

The per-game build files still name the original working layout's relative paths in places; they are being moved onto
this tree.
