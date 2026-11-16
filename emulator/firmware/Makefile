# Synthetic mask ROM stub for the SL6801 M1 bring-up.
#
# The stub is loaded at 0x10000000.  It provides:
#   - reset vector (SP + PC)
#   - bootloader copy 0x00C00060 -> 0x0081FBC0
#   - FIRM header/context population at 0x0082CA2C
#   - HLE stubs for printf/memcpy/memset/malloc/free
#
# Build: make
# Output: build/rom_stub.bin

TOOLCHAIN ?= $(abspath ../../tools/arm-toolchain/arm-gnu-toolchain-13.3.rel1-x86_64-arm-none-eabi)
# Use the bundled toolchain when present, otherwise whatever is in PATH.
ifeq ($(wildcard $(TOOLCHAIN)/bin/arm-none-eabi-gcc),)
CC        := arm-none-eabi-gcc
OBJCOPY   := arm-none-eabi-objcopy
SIZE      := arm-none-eabi-size
else
CC        := $(TOOLCHAIN)/bin/arm-none-eabi-gcc
OBJCOPY   := $(TOOLCHAIN)/bin/arm-none-eabi-objcopy
SIZE      := $(TOOLCHAIN)/bin/arm-none-eabi-size
endif
BUILD     := build
TARGET    := $(BUILD)/rom_stub.elf
BIN       := $(BUILD)/rom_stub.bin

CFLAGS := -mcpu=cortex-m4 -mthumb -nostdlib -nostartfiles -T rom_stub.ld

.PHONY: all clean size

all: $(BIN)

$(BUILD):
	mkdir -p $(BUILD)

$(TARGET): rom_stub.S rom_stub.ld | $(BUILD)
	$(CC) $(CFLAGS) -o $@ rom_stub.S
	$(SIZE) $@

$(BIN): $(TARGET)
	$(OBJCOPY) -O binary $< $@
	@echo "rom_stub.bin: $$(stat -c%s $@) bytes (load at 0x10000000)"

size: $(TARGET)
	$(SIZE) $<

clean:
	rm -rf $(BUILD)
