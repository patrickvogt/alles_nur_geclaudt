# ANG - Alles nur geclaudt
# Use ./build.sh - it fetches the toolchain and libdragon and then runs this
# Makefile. Calling "make" directly needs N64_INST pointing to an installed libdragon.
BUILD_DIR = build
SOURCE_DIR = src
include $(N64_INST)/include/n64.mk

N64_CFLAGS += -O2 -Wno-error
# ANG_AUDIO=0 (./build.sh --no-audio): no sound at all, for speed comparisons;
# ANG_AUDIO=low (./build.sh --audio-rate-low): 22050 instead of 32000 Hz, faster
ROM = alles_nur_geclaudt
ifeq ($(ANG_AUDIO),0)
N64_CFLAGS += -DGB_NO_AUDIO
ROM = alles_nur_geclaudt_noaudio
endif
ifeq ($(ANG_AUDIO),low)
N64_CFLAGS += -DANG_AUDIO_RATE=22050
ROM = alles_nur_geclaudt_audiolow
endif

all: $(ROM).z64

OBJS = $(BUILD_DIR)/main.o $(BUILD_DIR)/gb.o $(BUILD_DIR)/cart.o

# one .text/.rodata section for the emulator core, so gb.c can align it to
# the cache sizes (fixed cache layout, see gb.h); the simulator in sim/ runs
# this very object file
$(BUILD_DIR)/gb.o: CFLAGS += -fno-function-sections -fno-data-sections -fno-toplevel-reorder

$(ROM).z64: N64_ROM_TITLE = "ALLES NUR GECLAUDT"
$(BUILD_DIR)/$(ROM).elf: $(OBJS)

clean:
	rm -rf $(BUILD_DIR) alles_nur_geclaudt.z64 alles_nur_geclaudt_noaudio.z64 alles_nur_geclaudt_audiolow.z64

-include $(wildcard $(BUILD_DIR)/*.d)

.PHONY: all clean
