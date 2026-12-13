# ANG - Alles nur geclaudt
# Use ./build.sh - it fetches the toolchain and libdragon and then runs this
# Makefile. Calling "make" directly needs N64_INST pointing to an installed libdragon.
BUILD_DIR = build
SOURCE_DIR = src
include $(N64_INST)/include/n64.mk

N64_CFLAGS += -O2 -Wno-error

all: alles_nur_geclaudt.z64

OBJS = $(BUILD_DIR)/main.o $(BUILD_DIR)/gb.o $(BUILD_DIR)/cart.o

# one .text/.rodata section for the emulator core, so gb.c can align it to
# the cache sizes (fixed cache layout, see gb.h); the simulator in sim/ runs
# this very object file
$(BUILD_DIR)/gb.o: CFLAGS += -fno-function-sections -fno-data-sections -fno-toplevel-reorder

alles_nur_geclaudt.z64: N64_ROM_TITLE = "ALLES NUR GECLAUDT"
$(BUILD_DIR)/alles_nur_geclaudt.elf: $(OBJS)

clean:
	rm -rf $(BUILD_DIR) alles_nur_geclaudt.z64

-include $(wildcard $(BUILD_DIR)/*.d)

.PHONY: all clean
