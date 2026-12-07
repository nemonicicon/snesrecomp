#!/bin/sh
# regen.sh: regenerate Star Fox's 65816 C (src/gen_native of the game project) from its recipe and coverage profiles,
# then the native passes: cycle counting dropped, shared return blocks and prologues (shrink_gen.py), registers in C
# locals and the shared call/return helpers (regs_local.py), funcs.h.
#   GAME_PROJECT        the Star Fox game project checkout (recomp_native/, src/gen_native)
#   SNES_ROM            your own dump of the game (Rev 2)
#   SNESRECOMP_ANALYZE_BIN  the analyzer (recompiler-rs) binary
set -e
: "${GAME_PROJECT:?set GAME_PROJECT}" "${SNES_ROM:?set SNES_ROM}" "${SNESRECOMP_ANALYZE_BIN:?set SNESRECOMP_ANALYZE_BIN}"
HERE=$(cd "$(dirname "$0")" && pwd)
ENGINE=$(cd "$HERE/../../.." && pwd)
PROFS=""; for f in "$GAME_PROJECT"/recomp_native/coverage/*.json; do [ -e "$f" ] && PROFS="$PROFS --profile-manifest $f"; done
python "$ENGINE/tools/v2_emit.py" --rom "$SNES_ROM" --cfg-dir "$GAME_PROJECT/recomp_native" --out-dir "$GAME_PROJECT/src/gen_native" --cfg-roots --no-host-root-scan $PROFS
python "$HERE/../../passes/strip_cycles.py" "$GAME_PROJECT/src/gen_native"
python "$HERE/../../passes/shrink_gen.py" "$GAME_PROJECT/src/gen_native"
python "$HERE/../../passes/regs_local.py" "$GAME_PROJECT/src/gen_native"
python "$ENGINE/tools/v2_sync_funcs_h.py" --cfg-dir "$GAME_PROJECT/recomp_native" --out "$GAME_PROJECT/src/gen_native/funcs.h"
