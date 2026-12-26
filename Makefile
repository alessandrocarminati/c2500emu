# c2500emu - Cisco 2500 emulator
CC      ?= cc
CFLAGS  ?= -O2 -g
WARN    := -Wall -Wextra -Wshadow -Wno-unused-parameter
CPPFLAGS += -Isrc -Isrc/cpu -Ibuild/gen -DMUSASHI_CNF='"c2500_m68kconf.h"' -D_GNU_SOURCE
LDLIBS  += -lm

BUILD   := build
MUSASHI := src/cpu/musashi

APP_SRC := src/main.c src/machine.c src/bus.c src/cpu.c src/intc.c src/loader.c src/log.c src/state.c src/monitor.c src/idle.c src/ags_cards.c \
           src/dev/sysctl.c src/dev/nvram.c src/dev/cookie.c src/dev/timer.c \
           src/dev/duart.c src/dev/flash.c src/dev/lance.c src/dev/hd64570.c src/dev/tms380.c src/dev/mc68302.c src/dev/cd2430.c src/dev/ags_sysctl.c src/dev/ags_nvram.c src/dev/ags_csce.c src/dev/ags_mci.c src/dev/c4000_sysctl.c src/dev/c4000_eim.c src/dev/scc.c src/host/auxline.c src/host/lines.c src/host/env.c src/host/console.c src/host/net.c
APP_OBJ := $(APP_SRC:src/%.c=$(BUILD)/%.o)
MCI_UNIT_OBJ := $(BUILD)/tests/ags_mci_unit.o $(BUILD)/dev/ags_mci.o \
                $(BUILD)/host/net.o $(BUILD)/state.o $(BUILD)/intc.o $(BUILD)/log.o $(BUILD)/bus.o
TIMER_UNIT_OBJ := $(BUILD)/tests/ags_timer_unit.o $(BUILD)/dev/timer.o $(BUILD)/log.o
CSCE_UNIT_OBJ := $(BUILD)/tests/ags_csce_unit.o $(BUILD)/dev/ags_csce.o $(BUILD)/log.o
SCC_UNIT_OBJ := $(BUILD)/tests/ags_scc_unit.o $(BUILD)/dev/scc.o
C4000_SYSCTL_UNIT_OBJ := $(BUILD)/tests/c4000_sysctl_unit.o \
                         $(BUILD)/dev/c4000_sysctl.o $(BUILD)/log.o
C4000_EIM_UNIT_OBJ := $(BUILD)/tests/c4000_eim_unit.o \
                      $(BUILD)/dev/c4000_eim.o $(BUILD)/dev/lance.o \
                      $(BUILD)/dev/c4000_sysctl.o $(BUILD)/log.o

# Musashi is third-party code: build it without our warning set.
M68K_OBJ := $(BUILD)/m68k/m68kcpu.o $(BUILD)/m68k/m68kdasm.o $(BUILD)/m68k/m68kops.o \
            $(BUILD)/m68k/softfloat.o

all: c2500emu udpswitch $(BUILD)/ags_mci_unit $(BUILD)/ags_timer_unit $(BUILD)/ags_csce_unit $(BUILD)/ags_scc_unit $(BUILD)/c4000_sysctl_unit $(BUILD)/c4000_eim_unit

c2500emu: $(APP_OBJ) $(M68K_OBJ)
	$(CC) $(CFLAGS) -o $@ $^ $(LDLIBS)

$(BUILD)/%.o: src/%.c | $(BUILD)/gen/m68kops.h
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARN) -MMD -MP -c -o $@ $<

# ---- Musashi ----------------------------------------------------------------
$(BUILD)/m68kmake: $(MUSASHI)/m68kmake.c
	@mkdir -p $(BUILD)
	$(CC) -O1 -o $@ $<

$(BUILD)/gen/m68kops.c $(BUILD)/gen/m68kops.h: $(BUILD)/m68kmake $(MUSASHI)/m68k_in.c patches/musashi-ubsan-shift.patch
	@mkdir -p $(BUILD)/gen
	$(BUILD)/m68kmake $(BUILD)/gen $(MUSASHI)/m68k_in.c
	# Musashi is third-party (do not modify in place): its generated ops
	# compute bit masks with signed "1 << n" (n up to 31 -> signed shift
	# overflow, which UBSan flags on full IOS/GS boots). The unsigned-literal
	# patch is applied on top of the GENERATED file only; see its header.
	patch --forward -p1 < patches/musashi-ubsan-shift.patch

M68K_CFLAGS = $(CPPFLAGS) -I$(MUSASHI) $(CFLAGS) -w

$(BUILD)/m68k/m68kops.o: $(BUILD)/gen/m68kops.c
	@mkdir -p $(dir $@)
	$(CC) $(M68K_CFLAGS) -c -o $@ $<

$(BUILD)/m68k/%.o: $(MUSASHI)/%.c $(BUILD)/gen/m68kops.h
	@mkdir -p $(dir $@)
	$(CC) $(M68K_CFLAGS) -c -o $@ $<

$(BUILD)/m68k/softfloat.o: $(MUSASHI)/softfloat/softfloat.c
	@mkdir -p $(dir $@)
	$(CC) $(M68K_CFLAGS) -c -o $@ $<

# ---- tests ------------------------------------------------------------------
$(BUILD)/ags_mci_unit: $(MCI_UNIT_OBJ)
	$(CC) $(CFLAGS) -o $@ $^ $(LDLIBS)

$(BUILD)/tests/ags_mci_unit.o: tests/ags_mci_unit.c
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARN) -MMD -MP -c -o $@ $<

$(BUILD)/ags_timer_unit: $(TIMER_UNIT_OBJ)
	$(CC) $(CFLAGS) -o $@ $^ $(LDLIBS)

$(BUILD)/tests/ags_timer_unit.o: tests/ags_timer_unit.c
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARN) -MMD -MP -c -o $@ $<

$(BUILD)/ags_csce_unit: $(CSCE_UNIT_OBJ)
	$(CC) $(CFLAGS) -o $@ $^ $(LDLIBS)

$(BUILD)/tests/ags_csce_unit.o: tests/ags_csce_unit.c
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARN) -MMD -MP -c -o $@ $<

$(BUILD)/ags_scc_unit: $(SCC_UNIT_OBJ)
	$(CC) $(CFLAGS) -o $@ $^ $(LDLIBS)

$(BUILD)/tests/ags_scc_unit.o: tests/ags_scc_unit.c
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARN) -MMD -MP -c -o $@ $<

$(BUILD)/c4000_sysctl_unit: $(C4000_SYSCTL_UNIT_OBJ)
	$(CC) $(CFLAGS) -o $@ $^ $(LDLIBS)

$(BUILD)/tests/c4000_sysctl_unit.o: tests/c4000_sysctl_unit.c
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARN) -MMD -MP -c -o $@ $<

$(BUILD)/c4000_eim_unit: $(C4000_EIM_UNIT_OBJ)
	$(CC) $(CFLAGS) -o $@ $^ $(LDLIBS)

$(BUILD)/tests/c4000_eim_unit.o: tests/c4000_eim_unit.c
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARN) -MMD -MP -c -o $@ $<

# Stand-alone tools: no emulator code, no dependencies.
udpswitch: tools/udpswitch.c
	$(CC) $(CFLAGS) $(WARN) -o $@ $<

test: c2500emu udpswitch $(BUILD)/ags_mci_unit $(BUILD)/ags_timer_unit $(BUILD)/ags_csce_unit $(BUILD)/ags_scc_unit $(BUILD)/c4000_sysctl_unit $(BUILD)/c4000_eim_unit
	tests/run.sh

clean:
	rm -rf $(BUILD) c2500emu udpswitch

# Refuse Cisco boot ROM / IOS images in HEAD's history (see IOS/README.md)
check-ios:
	python3 scripts/ios-guard.py HEAD

install-hooks:
	sh scripts/install-hooks.sh

.PHONY: all test clean check-ios install-hooks
-include $(APP_OBJ:.o=.d)
-include $(BUILD)/tests/ags_mci_unit.d
-include $(BUILD)/tests/ags_timer_unit.d
-include $(BUILD)/tests/ags_csce_unit.d
-include $(BUILD)/tests/ags_scc_unit.d
-include $(BUILD)/tests/c4000_sysctl_unit.d
-include $(BUILD)/tests/c4000_eim_unit.d
