# The bsnes reference harness

`tools/n64/run_reference.sh <rom> <route> <out_dir> [frames] [poll_sites.txt]` runs a route on bsnes v115 through
`tools/snesref`, headless, with the core options at their hardware settings, and writes:

- `hashes.txt`: `H` lines at each **frame point** (a WAI executed, or, for a game that spins instead of executing WAI,
  the first poll-loop branch the CPU executes after an interrupt, given by `tools/n64/poll_sites.py` from the recipe's
  `wait_poll` entries) with WRAM/VRAM/CGRAM/OAM hashes; `N`, `I`, `V` lines at each NMI, IRQ and VBlank start (`spins`
  counts the poll-branch executions since the previous interrupt). A VBlank with no frame point since the previous one
  is a lag frame.
- `exec.cpu.txt`, `exec.smp.txt`, `exec.gsu.txt`: every 65816 instruction start (24-bit PC with E/M/X bits), every
  SPC700 instruction start, every Super FX opcode fetch address the run executed.
- `r%05u.*.bin` at chosen frame points (`SNESREF_HASH_DUMP_LIST`, `SNESREF_HASH_DUMP_DIR`).

The native PC harness prints `H f=N wram=.. vram=..` and `HC f=N cgram=.. oam=..` at its own frame point (the main
thread waiting, before the frame's interrupts) with `--hash-log`. `tools/n64/compare_reference.py hashes` pairs native
frames with reference frame points by VRAM+CGRAM+OAM state, in order, and reports the pairing, the pace between state
changes and the reference's lag frames; `compare_reference.py dumps` diffs WRAM, CGRAM and OAM at the pairs.

## The core's exports

snesref binds these optional exports of the libretro core (a bsnes v115 build carrying them; the patch is not part of
this repository):

| Export | Meaning |
|---|---|
| `unsigned snesref_bs_version(void)` | 1 |
| `void snesref_bs_set_event_hook(void (*)(unsigned kind))` | called between instructions: 1 WAI executed (not a resumed wait), 2 NMI taken, 3 VBlank start (NMI enabled or not), 4 IRQ taken, 5 poll site |
| `void snesref_bs_trace_enable(void)` | start the executed-address traces |
| `const uint8_t *snesref_bs_trace(unsigned which, size_t *size)` | 0: 65816 (16 MiB, bit E<<2\|M<<1\|X per PC), 1: SPC700 (64 KiB), 2: Super FX (16 MiB) |
| `int snesref_bs_cgram(uint8_t *out512)`, `int snesref_bs_oam(uint8_t *out544)` | CGRAM as words, OAM as read back through $2138 (accurate PPU) |
| `void snesref_bs_poll_add(unsigned pc24)`, `unsigned snesref_bs_poll_spins_take(void)` | poll sites; their executions since the last call |
| `retro_get_memory_data(RETRO_MEMORY_SYSTEM_RAM / VIDEO_RAM)` | WRAM and VRAM |

## First comparison (Zombies Ate My Neighbors, Star Fox Rev 2)

- The picture state agrees: with no input, 97% (ZAMN, 4,000 frames) and 94% (Star Fox, 3,000 frames) of native frames
  pair with reference frame points in order, and CGRAM and OAM are byte-equal at every pair with dumps.
- WRAM is never byte-equal at paired frames: stack residue below S, state advanced per interrupt or VBlank (ZAMN's
  frame counter equals the native frame number natively and is ahead by the boot NMIs plus one per lag frame on
  bsnes), interrupt-phase flags, and fields still to be attributed.
- The native runtime had no CPU time: bsnes spends 9% (ZAMN) and 32-42% (Star Fox) of VBlanks in lag frames the native
  port did not have, and Star Fox takes about 3.5 IRQs per VBlank where the native runtime took one per wait. Hence the
  time model (PIPELINE.md, part 5).
- Routes numbered in frames press buttons at different game moments once the two sides' pace differs; routes need
  game-relative steps.
