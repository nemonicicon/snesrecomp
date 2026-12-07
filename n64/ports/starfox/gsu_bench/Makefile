# gsu_bench: N64_INST=<libdragon toolchain> make -j12 (MSYS2 MINGW64) -> gsu_bench.z64
BUILD_DIR := build
SOURCE_DIR := .
include $(N64_INST)/include/n64.mk
CFLAGS += -I.. -I../gsu -O2 $(BENCH)
all: gsu_bench.z64
$(BUILD_DIR)/gsu_code.o: ../gsu/gen/gsu_code.c ../gsu/gsu_rt.h
	@mkdir -p $(dir $@)
	@echo "    [CC] $<"
	$(N64_CC) -c $(N64_CFLAGS) -I../gsu -O2 -w -o $@ $<
$(BUILD_DIR)/gsu_bench.dfs: $(wildcard filesystem/tasks/*.bin) filesystem/tasks.txt filesystem/starfox.sfc
$(BUILD_DIR)/gsu_bench.elf: $(BUILD_DIR)/main.o $(BUILD_DIR)/gsu_code.o
gsu_bench.z64: N64_ROM_TITLE = "GSU BENCH"
gsu_bench.z64: $(BUILD_DIR)/gsu_bench.dfs
clean:
	rm -rf $(BUILD_DIR) gsu_bench.z64
