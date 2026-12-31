ROOT := ../../..
NDK_LLVM_BIN := $(shell dirname "$$(command -v clang 2>/dev/null)" 2>/dev/null)
ifeq ($(origin CC),default)
CC := $(NDK_LLVM_BIN)/clang
endif
ifeq ($(origin LD),default)
LD := $(NDK_LLVM_BIN)/ld.lld
endif
ifeq ($(origin OBJCOPY),undefined)
OBJCOPY := $(NDK_LLVM_BIN)/llvm-objcopy
endif
ifeq ($(strip $(NM)),)
NM := $(NDK_LLVM_BIN)/llvm-nm
endif

KCFI ?= 0
SIGNING_KEY ?= $(HOME)/.age/keys/age_ed25519_private.pem

CFLAGS := --target=aarch64-none-elf -std=gnu11 -Os -Wall -Wextra -Werror
CFLAGS += -ffreestanding -nostdlib -fno-builtin -fno-stack-protector
CFLAGS += -fno-pic -fno-pie -I$(ROOT)/include
CFLAGS += -MMD -MP
# Test scope: 0 = all, 1 = module heap only, 2 = physical memory only.
MODE ?= 0
CFLAGS += -DMEMTEST_MODE=$(MODE)
ifeq ($(KCFI),1)
CFLAGS += -fsanitize=kcfi
endif

.PHONY: all clean verify signed

all: module.xox

entry.o: entry.c
	$(CC) $(CFLAGS) -c $< -o $@

module.elf: entry.o module.ld
	$(LD) -nostdlib --build-id=none -T module.ld entry.o -o $@

text.bin: module.elf
	$(OBJCOPY) -O binary --only-section=.text $< $@

module.xox: entry.o manifest.json
	python3 $(ROOT)/scripts/elf2xox.py entry.o --manifest manifest.json \
		-o module.xox

verify: module.xox
	python3 $(ROOT)/scripts/xox4_tool.py verify module.xox

signed: module.xox
	python3 $(ROOT)/scripts/xox4_tool.py sign-ed25519 \
		module.xox $(SIGNING_KEY) -o module.signed.xox

clean:
	rm -f entry.o entry.d module.elf text.bin module.xox module.signed.xox

-include entry.d
