# The N64 pipeline

One pipeline that any SNES ROM goes through, with gates that decide mechanically whether a build is ready for
hardware.

## Parts

1. **Reference.** bsnes v115 (accuracy-relevant options at their hardware settings: no fast PPU/DSP, no overclock, no
   HD mode 7, coprocessors from firmware, hotfixes off, entropy none) driven by snesref with the same route scripts as
   the native harness: per-frame state (WRAM, VRAM, CGRAM, OAM), picture, audio, and executed-address traces of the
   65816, SPC700 and coprocessors. This is the definition of correct. See [REFERENCE.md](REFERENCE.md).
2. **Discovery, complete by measure.** Static decoding with M/X tracking and general detectors for indirect control
   flow (jump tables, PHA/RTS and PHA/RTL dispatch, pointers in ROM data), plus harvesting the reference's traces along
   many routes. A coverage report classes every ROM byte and lists every indirect jump with its target set and where the
   set came from. With no interpreter, a missing compiled body is a stop naming the PC; one command turns such a stop
   into a recipe root.
3. **Code generation for the N64.** What `passes/` does today, by construction: registers, flags and widths in C
   locals written back only where something outside the function can look; M/X-specialised code with run-time width
   tests only where the width is not proven; memory accesses classified when generated; the call ABI reduced to what the
   game's stack use needs; size and speed reported per bank.
4. **One runtime.** One hardware layer and frame scheduler for all games; per-game files only for named per-game facts.
5. **A time model.** The SNES CPU's cycles counted (the generator's per-block charges), interrupts taken when a SNES
   would take them (the main thread suspended at safe points, its registers written back), DMA and coprocessor time
   counted. Games then run at their SNES speed, with their slowdown, and their state is comparable with the reference
   byte for byte apart from stack residue.
6. **The picture.** A complete PPU on the RSP and RDP: BG modes 0-7, sprites, windows, colour math, mosaic,
   offset-per-tile, hi-res, interlace, mode 7 with per-line matrices, everything HDMA changes per line. Checked frame by
   frame against the reference. An unimplemented feature is a build failure.
7. **Sound.** Every game's SPC700 driver recompiled; the S-DSP on the RSP; checked against the reference's audio.
8. **Coprocessors.** Each chip's program translated the same way (Super FX/GSU, SA-1 through the 65816 generator,
   DSP-n and Cx4 from their firmware); chips without a program as N64-layer functions checked against the reference.

## Gates, in order

1. Coverage: no indirect jump in reached code with an unknown target set and no named reason.
2. Exact against the reference on the PC: per-frame game state and picture equal to bsnes on every route (stack
   residue named).
3. Features: nothing unimplemented on any route.
4. Sound: audio against the reference.
5. Fit: heap at boot above a margin; stack probes on every route.
6. Speed on a cycle-tested N64 reference runner.
7. Hardware.
