#!/bin/sh
# regen.sh: regenerate the native recipe's C (src/gen_native) of the ZAMN game project from recomp_native/ with every
# coverage profile, then drop the generator's cycle counting (strip_cycles.py).
#   GAME_PROJECT  the game project checkout (its recomp_native/ and tools/regen.sh)
#   SNES_ROM      your own dump of the game
set -e
: "${GAME_PROJECT:?set GAME_PROJECT}" "${SNES_ROM:?set SNES_ROM}"
HERE=$(cd "$(dirname "$0")" && pwd)
cd "$GAME_PROJECT"
PROFILES=""
for p in recomp_native/coverage/*.json recomp_native/coverage/*.jsonl; do [ -e "$p" ] && PROFILES="$PROFILES --profile $p"; done
sh tools/regen.sh --rom "$SNES_ROM" --cfg-dir recomp_native --out-dir src/gen_native --cfg-roots $PROFILES --no-tests
python "$HERE/../../passes/strip_cycles.py" src/gen_native
