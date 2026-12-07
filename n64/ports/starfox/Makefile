# Makefile -- PC harness for the native Star Fox SNES -> N64 port (MinGW gcc).
PROJ := ../StarFoxSNESRecomp
SR   := $(PROJ)/snesrecomp/runner/src
GEN  := $(PROJ)/src/gen_native
NAT  := ../native
OUT  ?= build_pc
CC   := gcc

INC := -I. -I$(NAT) -Igsu -I$(SR) -I$(SR)/snes -I$(PROJ)/src -I$(GEN) -I$(PROJ)/recomp_native -I$(PROJ)/build/snesrecomp_rom_identity
DEFS := -DSNESRECOMP_HAS_GENERATED_CODE=1 -DNATIVE_HAVE_SPC_DRIVER=0
# Star Fox's compiled code nests deeper than ZAMN's (its script interpreter JMPs back to the dispatcher after every
# script instruction, a nested host call each): the call-depth capacity and the main fiber's host stack for the PC.
DEFS += -DRECOMP_STACK_DEPTH=4096 -DCORO_STACK=8388608u -DNATIVE_SMALL_CODE=1 $(EXTRA)
GEN_CFLAGS := -std=gnu11 -O1 -w $(INC) $(DEFS) -include $(NAT)/native_gen_prelude.h
SR_CFLAGS   = -std=gnu11 -O2 -w $(INC) $(DEFS) $(SR_COMMON) $(SR_FILE)
SR_COMMON := -DSNESRECOMP_DEBUG_RINGS=0 -DSNESRECOMP_TRACE=0 -DSNESRECOMP_QA_STOP_ON_MISS=0
$(OUT)/sr/cpu_state.o: SR_FILE := -DSNESRECOMP_CPU_HW_DIAGNOSTICS=0 -DSNESRECOMP_DISPATCH_HISTORY=0 -DNATIVE_SUPERFX_RAM=1
$(OUT)/sr/snes/apu.o: SR_FILE := -DSNESRECOMP_APU_NATIVE=1 -DSNESRECOMP_SPC_DIAGNOSTICS=0
$(OUT)/sr/snes/dsp.o: SR_FILE := -DSNESRECOMP_DSP_NATIVE_MIX=1
$(OUT)/sr/snes/spc.o: SR_FILE := -DSNESRECOMP_SPC_COVERAGE=1
$(OUT)/sr/snes/dsp_clock.o: SR_FILE := -DSNESRECOMP_DSP_NATIVE_MIX=1

NAT_CFLAGS := -std=gnu11 -O2 -Wall -Wextra -Wno-unused-parameter $(INC) $(DEFS)

GEN_SRC := $(wildcard $(GEN)/*.c)
GEN_OBJ := $(patsubst $(GEN)/%.c,$(OUT)/gen/%.o,$(GEN_SRC))
SR_SRC  := $(SR)/cpu_state.c $(SR)/crc32.c \
           $(SR)/snes/apu.c $(SR)/snes/spc.c $(SR)/snes/dsp.c $(SR)/snes/dsp_clock.c
SR_OBJ  := $(patsubst $(SR)/%.c,$(OUT)/sr/%.o,$(SR_SRC))
SHARED_NAT := native_abi.c native_tier.c native_ppu.c native_dl.c native_coro_pc.c pc_main.c native_apu.c native_dsp.c
SHARED_OBJ := $(patsubst %.c,$(OUT)/nat/%.o,$(SHARED_NAT))
LOCAL_OBJ  := $(OUT)/local/sf_hw.o $(OUT)/local/sf_sched.o $(OUT)/gsu/gsu_code.o

$(OUT)/starfox_native.exe: $(GEN_OBJ) $(SR_OBJ) $(SHARED_OBJ) $(LOCAL_OBJ)
	$(CC) -o $@ $^ -lm

$(OUT)/gen/%.o: $(GEN)/%.c
	@mkdir -p $(dir $@)
	$(CC) $(GEN_CFLAGS) -c $< -o $@

$(OUT)/sr/%.o: $(SR)/%.c
	@mkdir -p $(dir $@)
	$(CC) $(SR_CFLAGS) -c $< -o $@

$(OUT)/nat/%.o: $(NAT)/%.c
	@mkdir -p $(dir $@)
	$(CC) $(NAT_CFLAGS) -c $< -o $@

$(OUT)/local/%.o: %.c gsu/gsu_rt.h
	@mkdir -p $(dir $@)
	$(CC) $(NAT_CFLAGS) -c $< -o $@

$(OUT)/gsu/gsu_code.o: gsu/gen/gsu_code.c gsu/gsu_rt.h
	@mkdir -p $(dir $@)
	$(CC) -std=gnu11 -O1 -w -Igsu -c $< -o $@

clean:
	rm -rf $(OUT)

.PHONY: clean
