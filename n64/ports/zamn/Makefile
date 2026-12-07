# Makefile -- the PC harness of the native ZAMN runtime (MinGW gcc).
#   make            -> build_pc/zamn_native.exe
# Inputs: the native recipe's generated C (src/gen_native, from recomp_native/), snesrecomp's cpu_state.c (memory
# routing, dispatch lookup) and crc32.c (the ROM check), and the stage-1 APU stand-in (snesrecomp's SPC700 + S-DSP).
# No interpreter, no emulated CPU, no cycle model is linked.
PROJ := ../ZombiesAteMyNeighborsSNESRecomp
SR   := $(PROJ)/snesrecomp/runner/src
GEN  := $(PROJ)/src/gen_native
OUT  := build_pc
CC   := gcc

INC := -I. -I$(SR) -I$(SR)/snes -I$(PROJ)/src -I$(GEN) -I$(PROJ)/recomp_native -I$(PROJ)/build/snesrecomp_rom_identity
DEFS := -DSNESRECOMP_HAS_GENERATED_CODE=1
GEN_CFLAGS := -std=gnu11 -O1 -w $(INC) $(DEFS) -include native_gen_prelude.h
SR_CFLAGS  = -std=gnu11 -O2 -w $(INC) $(DEFS) $(SR_COMMON) $(SR_FILE)
# snesrecomp's objects get the same settings the reference PC build gives them (its build.ninja; zamn64/pc_defines.mk):
# diagnostics off, the APU's native stepping, the S-DSP's sample mixer (without it snesrecomp falls back to the
# clock-by-clock reference S-DSP).
SR_COMMON := -DSNESRECOMP_DEBUG_RINGS=0 -DSNESRECOMP_TRACE=0 -DSNESRECOMP_QA_STOP_ON_MISS=0
$(OUT)/sr/cpu_state.o: SR_FILE := -DSNESRECOMP_CPU_HW_DIAGNOSTICS=0 -DSNESRECOMP_DISPATCH_HISTORY=0
$(OUT)/sr/snes/apu.o: SR_FILE := -DSNESRECOMP_APU_NATIVE=1 -DSNESRECOMP_SPC_DIAGNOSTICS=0
$(OUT)/sr/snes/dsp.o: SR_FILE := -DSNESRECOMP_DSP_NATIVE_MIX=1
$(OUT)/sr/snes/spc.o: SR_FILE := -DSNESRECOMP_SPC_COVERAGE=1   # the addresses the SPC700 stand-in runs (driver analysis)
$(OUT)/sr/snes/dsp_clock.o: SR_FILE := -DSNESRECOMP_DSP_NATIVE_MIX=1   # dsp_clock.c decides which mixer runs

NAT_CFLAGS := -std=gnu11 -O2 -Wall -Wextra -Wno-unused-parameter $(INC) $(DEFS)

GEN_SRC := $(wildcard $(GEN)/*.c)
GEN_OBJ := $(patsubst $(GEN)/%.c,$(OUT)/gen/%.o,$(GEN_SRC))
SR_SRC  := $(SR)/cpu_state.c $(SR)/crc32.c \
           $(SR)/snes/apu.c $(SR)/snes/spc.c $(SR)/snes/dsp.c $(SR)/snes/dsp_clock.c
SR_OBJ  := $(patsubst $(SR)/%.c,$(OUT)/sr/%.o,$(SR_SRC))
NAT_SRC := native_abi.c native_tier.c native_hw.c native_ppu.c native_dl.c native_sched.c native_coro_pc.c pc_main.c \
           native_apu.c native_dsp.c
NAT_OBJ := $(patsubst %.c,$(OUT)/nat/%.o,$(NAT_SRC))
# The sound driver recompiled from the ARAM the game uploads (spc/regen_spc.sh; derived from the ROM, never committed).
# Without it the harness builds and runs with the responder or the stand-in (the first build, to dump the ARAM).
SPC_SRC := $(wildcard spc/gen/spc_driver.c)
SPC_OBJ := $(patsubst spc/gen/%.c,$(OUT)/spc/%.o,$(SPC_SRC))
NAT_CFLAGS += -DNATIVE_HAVE_SPC_DRIVER=$(if $(SPC_SRC),1,0)

$(OUT)/zamn_native.exe: $(GEN_OBJ) $(SR_OBJ) $(NAT_OBJ) $(SPC_OBJ)
	$(CC) -o $@ $^ -lm

$(OUT)/nat/native_apu.o $(OUT)/nat/pc_main.o: $(SPC_SRC) Makefile

$(OUT)/spc/%.o: spc/gen/%.c native_spc.h
	@mkdir -p $(dir $@)
	$(CC) -std=gnu11 -O2 -w -I. -c $< -o $@

$(OUT)/gen/%.o: $(GEN)/%.c
	@mkdir -p $(dir $@)
	$(CC) $(GEN_CFLAGS) -c $< -o $@

$(OUT)/sr/%.o: $(SR)/%.c
	@mkdir -p $(dir $@)
	$(CC) $(SR_CFLAGS) -c $< -o $@

$(OUT)/nat/%.o: %.c native.h native_coro.h native_ppu.h native_dl.h native_spc.h native_dsp.h
	@mkdir -p $(dir $@)
	$(CC) $(NAT_CFLAGS) -c $< -o $@

clean:
	rm -rf $(OUT)/gen $(OUT)/sr $(OUT)/nat $(OUT)/zamn_native.exe

.PHONY: clean
