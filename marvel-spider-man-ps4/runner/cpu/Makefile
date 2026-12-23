# SPDX-License-Identifier: GPL-2.0-or-later
# libbbcpu-switch2.a: bbcpu (the x86-64 interpreter and translator) and its Switch glue.
#   make BUILD=OUTPUT_DIR ZYDIS_PREFIX=CROSS_BUILT_ZYDIS (build.sh does this)
ifeq ($(strip $(DEVKITPRO)),)
$(error Set DEVKITPRO to an ounce-devkit installation)
endif

ROOT := $(abspath ..)
BBCPU := $(ROOT)/bbcpu/src/cpu
BUILD ?= $(abspath ../../build/cpu)
ifeq ($(wildcard $(ZYDIS_PREFIX)/lib/libZydis.a),)
$(error Missing Zydis at ZYDIS_PREFIX: build with build.sh)
endif

include $(DEVKITPRO)/libounce/switch2_cpu.mk
CC := $(DEVKITPRO)/devkitA64/bin/aarch64-none-elf-gcc
AR := $(DEVKITPRO)/devkitA64/bin/aarch64-none-elf-ar
CFLAGS := $(SWITCH2_CPU) -mtp=soft -fPIE -O2 -g -std=gnu11 -Wall -Wextra \
          -ffunction-sections -fdata-sections -D__SWITCH__ -D__SWITCH2__ \
          -DBB_HAVE_BBCPU=1 -DZYAN_NO_LIBC=1 \
          -ffile-prefix-map=$(abspath ../..)=. \
          -I$(ROOT)/cpu/include \
          -I$(ROOT)/bbcpu/src \
          -I$(ROOT)/runtime/src \
          -I$(ZYDIS_PREFIX)/include -I.
ASFLAGS := $(SWITCH2_CPU) -mtp=soft -fPIE -g

BBCPU_C := $(filter-out $(BBCPU)/store_stubs.c,$(sort $(wildcard $(BBCPU)/*.c)))
BBCPU_O := $(patsubst $(BBCPU)/%.c,$(BUILD)/bbcpu-%.o,$(BBCPU_C))
# The released builds link in this order.
OBJECTS := $(BBCPU_O) $(BUILD)/bb_switch_cpu.o $(BUILD)/atomic16.o $(BUILD)/bbcpu-hostcall.o \
           $(BUILD)/bbcpu-store_stubs.o $(BUILD)/bb_switch_jit.o

.PHONY: all clean
all: $(BUILD)/libbbcpu-switch2.a

$(BUILD)/libbbcpu-switch2.a: $(OBJECTS)
	rm -f $@
	$(AR) rcs $@ $^

$(BUILD):
	mkdir -p $(BUILD)

$(BUILD)/bbcpu-%.o: $(BBCPU)/%.c | $(BUILD)
	$(CC) $(CFLAGS) -MMD -MP -c $< -o $@

$(BUILD)/bbcpu-interp.o: CFLAGS += -I$(DEVKITPRO)/libounce/include
$(BUILD)/bb_switch_jit.o: CFLAGS += -I$(DEVKITPRO)/libounce/include -I$(DEVKITPRO)/portlibs/switch2/include

$(BUILD)/%.o: %.c | $(BUILD)
	$(CC) $(CFLAGS) -MMD -MP -c $< -o $@

$(BUILD)/bbcpu-hostcall.o: $(BBCPU)/hostcall.S | $(BUILD)
	$(CC) $(ASFLAGS) -c $< -o $@

clean:
	rm -r -- $(BUILD)

-include $(OBJECTS:.o=.d)
