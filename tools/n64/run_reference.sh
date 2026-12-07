#!/bin/sh
# run_reference.sh <rom.sfc> <route.txt> <out_dir> [frames] [poll_sites.txt]
#
# The N64 pipeline's reference run (n64/docs/REFERENCE.md): a route on bsnes v115 (a libretro build with the
# snesref_bs_* exports, SNESREF_CORE) through tools/snesref, headless, with every core option at its
# hardware setting. Writes into <out_dir>:
#   hashes.txt   SNESREF_HASH_LOG: "H f=.. wram=.. vram=.. cgram=.. oam=.. at=wai|poll" at each frame point (a WAI
#                executed, or with [poll_sites.txt] the first poll-loop branch after an interrupt: where the native
#                harness waits), N/I/V lines at each NMI, IRQ and VBlank start (frontend.cpp)
#   r%05u.*.bin  with SNESREF_HASH_DUMP_LIST/SNESREF_HASH_DUMP_DIR set by the caller: WRAM, VRAM, CGRAM, OAM at those
#                frame points (compare_reference.py dumps)
#   exec.cpu.txt exec.smp.txt exec.gsu.txt   what the 65816, the SPC700 and the Super FX executed
#   audio.wav    the S-DSP's output
#   run.log      snesref's own log
set -e
ROM=${1:?rom}; ROUTE=${2:?route}; OUT=${3:?out dir}; FRAMES=${4:-}; POLL=${5:-}
CORE=${SNESREF_CORE:?set SNESREF_CORE to a bsnes v115 libretro core with the snesref_bs_* exports}
REF=${SNESREF_EXE:-$(cd "$(dirname "$0")/../.." && pwd)/build/snesref/snesref.exe}
mkdir -p "$OUT/dumps"
# Hardware settings: no fast PPU/DSP, no overclock or fast math, sprite limit and VRAM blocking kept, no deinterlace,
# no HD mode 7, gaussian interpolation, no echo shadow RAM, coprocessors from their firmware without delayed sync, no
# hotfixes, no run-ahead, no video filter; entropy None so runs repeat (power-on RAM zero-filled below).
export SNESREF_CORE_OPTIONS="bsnes_ppu_fast=OFF;bsnes_dsp_fast=OFF;bsnes_entropy=None;bsnes_hotfixes=OFF;\
bsnes_cpu_overclock=100;bsnes_sa1_overclock=100;bsnes_sfx_overclock=100;bsnes_cpu_fastmath=OFF;\
bsnes_ppu_deinterlace=OFF;bsnes_ppu_no_sprite_limit=OFF;bsnes_ppu_no_vram_blocking=OFF;bsnes_ppu_show_overscan=OFF;\
bsnes_mode7_scale=1x;bsnes_mode7_perspective=OFF;bsnes_mode7_supersample=OFF;bsnes_mode7_mosaic=OFF;\
bsnes_dsp_cubic=OFF;bsnes_dsp_echo_shadow=OFF;bsnes_coprocessor_delayed_sync=OFF;bsnes_coprocessor_prefer_hle=OFF;\
bsnes_run_ahead_frames=OFF;bsnes_blur_emulation=OFF;bsnes_video_filter=None"
export SNESREF_HEADLESS=1 SNESREF_FAST=1 SNESREF_WRAM_FILL=0 SNESREF_SCRIPT="$ROUTE" SNESREF_DUMP_DIR="$OUT/dumps"
export SNESREF_WAV="$OUT/audio.wav" SNESREF_HASH_LOG="$OUT/hashes.txt" SNESREF_EXEC_TRACE="$OUT/exec"
[ -n "$FRAMES" ] && export SNESREF_QUIT_FRAMES="$FRAMES"
# a game that spins instead of executing WAI: its poll sites (tools/n64/poll_sites.py) mark the frame point
[ -n "$POLL" ] && export SNESREF_POLL_FILE="$POLL"
set +e
"$REF" "$CORE" "$ROM" > "$OUT/run.log" 2>&1
rc=$?
echo "exit $rc" >> "$OUT/run.log"
echo "exit $rc ($OUT)"
exit $rc
