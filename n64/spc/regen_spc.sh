#!/bin/sh
# regen_spc.sh: the sound driver recompiled from the ROM into spc/gen/ (never committed: derived from the ROM).
# The ZAMN PC harness (ports/zamn, built) runs three frames with the silent responder and files the ARAM the game's
# boot upload leaves (NATIVE_ARAM_DUMP); spc_recomp.py then writes spc/gen/spc_driver.c from it.
#   SNES_ROM   your own dump of the game;  PC_HARNESS  the built zamn_native.exe
set -eu
: "${SNES_ROM:?set SNES_ROM}" "${PC_HARNESS:?set PC_HARNESS}"
cd "$(dirname "$0")"
mkdir -p gen
LINE=$(NATIVE_ARAM_DUMP=gen/aram_boot.bin "$PC_HARNESS" --rom "$SNES_ROM" --frames 3 --apu-responder | grep '^ARAM dump' || true)
[ -n "$LINE" ] || { echo "the upload did not jump within 3 frames: no ARAM dump"; exit 1; }
ENTRY=${LINE##* }
echo "$LINE"
PYTHONUTF8=1 python spc_recomp.py gen/aram_boot.bin "$ENTRY" gen/spc_driver.c
