# Arrogance (AGE) firmware Makefile

PLATFORM ?= plr110
PLATFORM_CONFIG := platforms/$(PLATFORM).mk

ifeq ($(wildcard $(PLATFORM_CONFIG)),)
$(error Unknown PLATFORM '$(PLATFORM)': missing $(PLATFORM_CONFIG))
endif

include $(PLATFORM_CONFIG)

# Kernel image is supplied by the user (vendor kernels are not distributed): only clean/help/payload targets do not need it.
ifeq ($(filter clean help layout-check outer_shell.bin inner_shell.bin,$(or $(MAKECMDGOALS),all)),)
ifeq ($(wildcard $(KERNEL_IMAGE)),)
$(error 缺少内核镜像 "$(KERNEL_IMAGE)"：把目标设备的 kernel 放到该路径，或改 platforms/$(PLATFORM).mk 里的 KERNEL_IMAGE；步骤见 docs/porting.md)
endif
endif

# Prefer a GNU cross toolchain when one is installed.  The Android NDK's
# LLVM tools are a portable fallback on macOS and Linux.
CROSS_COMPILE ?= aarch64-linux-gnu-
NDK_LLVM_BIN := $(shell dirname "$$(command -v clang 2>/dev/null)" 2>/dev/null)
AARCH64_GCC  := $(shell command -v $(CROSS_COMPILE)gcc 2>/dev/null)
TOOLCHAIN_CFLAGS :=
ASFLAGS += -I. -Iinclude -MMD -MP

ifeq ($(strip $(AARCH64_GCC)),)
  ifeq ($(origin CC),default)
    CC := $(if $(wildcard $(NDK_LLVM_BIN)/clang),$(NDK_LLVM_BIN)/clang,clang)
  endif
  ifeq ($(origin LD),default)
    LD := $(if $(wildcard $(NDK_LLVM_BIN)/ld.lld),$(NDK_LLVM_BIN)/ld.lld,ld.lld)
  endif
  ifeq ($(origin OBJCOPY),undefined)
    OBJCOPY := $(NDK_LLVM_BIN)/llvm-objcopy
  endif
  TARGET_TRIPLE ?= aarch64-none-elf
  TOOLCHAIN_CFLAGS += --target=$(TARGET_TRIPLE)
  ASFLAGS += --target=$(TARGET_TRIPLE)
else
  ifeq ($(origin CC),default)
    CC := $(AARCH64_GCC)
  endif
  ifeq ($(origin LD),default)
    LD := $(CROSS_COMPILE)ld
  endif
  ifeq ($(origin OBJCOPY),undefined)
    OBJCOPY := $(CROSS_COMPILE)objcopy
  endif
endif

ifeq ($(origin AS),default)
  AS := $(CC)
endif

CFLAGS := -std=gnu11 -O2 -Wall -nostdlib -ffreestanding
CFLAGS += -fno-stack-protector -fomit-frame-pointer -fno-exceptions
CFLAGS += -fno-builtin -I. -Iinclude
CFLAGS += -Ithird_party/monocypher/src -Ithird_party/monocypher/src/optional
CFLAGS += -march=armv8-a+crc+crypto -mstrict-align -mgeneral-regs-only
CFLAGS += -fno-pic -fno-pie
CFLAGS += -MMD -MP
CFLAGS += $(TOOLCHAIN_CFLAGS)

CPPFLAGS += -DKERNEL_BASE_ADDR=$(KERNEL_BASE_ADDR)ULL
CPPFLAGS += -DKERNEL_REGION_SIZE=$(KERNEL_REGION_SIZE)ULL
CPPFLAGS += -DMAX_KERNEL_SIZE=$(MAX_KERNEL_SIZE)ULL
CPPFLAGS += -DAGE_LOAD_ADDR=$(AGE_LOAD_ADDR)ULL
CPPFLAGS += -DAGE_STAGE_SIZE=$(AGE_STAGE_SIZE)ULL
CPPFLAGS += -DAGE_MODULE_HEAP_ADDR=$(AGE_MODULE_HEAP_ADDR)ULL
CPPFLAGS += -DAGE_MODULE_HEAP_SIZE=$(AGE_MODULE_HEAP_SIZE)ULL
CPPFLAGS += -DAGE_MODULE_HEAP_MIN_ADDR=$(AGE_MODULE_HEAP_MIN_ADDR)ULL
CPPFLAGS += -DAGE_MODULE_HEAP_MAX_ADDR=$(AGE_MODULE_HEAP_MAX_ADDR)ULL
CPPFLAGS += -DAGE_FAILOVER_TO_LINUX=$(AGE_FAILOVER)
CPPFLAGS += -DAGE_STANDALONE=$(AGE_STANDALONE)
CPPFLAGS += -DAGE_DTB_CAPACITY=$(AGE_DTB_CAPACITY)ULL
CPPFLAGS += -DAGE_IPC_SIZE=$(AGE_IPC_SIZE)ULL
CPPFLAGS += -DAGE_PERSIST_SIZE=$(AGE_PERSIST_SIZE)ULL
CPPFLAGS += -DAGE_XOX_POOL_SIZE=$(AGE_XOX_POOL_SIZE)ULL
CPPFLAGS += -DAGE_MODULE_MEMORY_LIMIT=$(AGE_MODULE_MEMORY_LIMIT)ULL
CPPFLAGS += -DAGE_INNER_OFFSET=$(INNER_OFFSET)ULL

# The AGE bundle starts at the region base and the inner shell sits at a fixed
# offset behind it, so the inner is linked where the bootloader actually drops
# it and needs no relocation.
INNER_OFFSET := 0x5000
AGE_INNER_ADDR := $(shell printf '0x%x' $$(( $(AGE_LOAD_ADDR) + $(INNER_OFFSET) )))
OUTER_LDFLAGS := --defsym=AGE_LINK_KERNEL_BASE=$(KERNEL_BASE_ADDR)
INNER_LDFLAGS := --defsym=AGE_LINK_LOAD_ADDR=$(AGE_INNER_ADDR)
INNER_LDFLAGS += --defsym=AGE_LINK_RESIDENT_LIMIT=$(AGE_RESIDENT_LIMIT)
INNER_LDFLAGS += --defsym=AGE_LINK_INNER_LIMIT=$(AGE_INNER_LIMIT)

OUTER_SIZE := 16384  # 16KB
# Debug builds: on a boot failure, boot Linux anyway so the written trace can be
# read from the Linux side.  Release builds halt, which is the strict behaviour.
AGE_FAILOVER ?= 0
# Standalone builds never enter Linux: after the resident is ready the boot CPU
# parks so the device stays in AGE.
AGE_STANDALONE ?= 0
BOOT_TEMPLATE ?=
BOOT_OUTPUT ?= arrogance_$(PLATFORM)_boot.img
BOOT_PAD_TO_TEMPLATE ?= 0
BOOT_REPACK_FLAGS = $(if $(filter 1 yes true,$(BOOT_PAD_TO_TEMPLATE)),--pad-to-template-size)
DIAGNOSTIC_PID ?= 1

.PHONY: all clean check layout-check verify unsigned-boot agent rust-memory diagnostic-xox hook-service-xox

all: arrogance_firmware.bin

agent:
	$(MAKE) -C host/android-agent

diagnostic-xox:
	$(MAKE) -C examples/xox/diagnostic PROFILE_BIN="$(PROFILE_BIN)" \
		DIAGNOSTIC_PID="$(DIAGNOSTIC_PID)" verify

hook-service-xox:
	$(MAKE) -C examples/xox/memtest verify
	$(MAKE) -C examples/xox/hook-service verify

# ============================================================
# Inner shell - loaded into the platform-configured Arrogance reserved region
# ============================================================

INNER_SRCS := age_header.S age_main.c resident/age_resident_entry.S
INNER_SRCS += resident/age_resident_exception.S
INNER_SRCS += resident/age_resident_call.S
INNER_SRCS += resident/age_resident.c resident/age_resident_executor.c
INNER_SRCS += resident/age_resident_mmu.c
INNER_SRCS += resident/age_resident_platform.c
INNER_SRCS += resident/age_resident_agent.c
INNER_SRCS += resident/age_resident_api.c
INNER_SRCS += resident/age_resident_physmem.c
INNER_SRCS += resident/age_resident_interrupt.c
INNER_SRCS += core/age_persist.c
INNER_SRCS += core/age_arm64_pt.c core/age_physmem.c core/age_kernel_task.c
INNER_SRCS += core/age_direct_mailbox.c core/age_kernel_anchors.c
INNER_SRCS += core/age_trace.c
INNER_SRCS += core/age_model.c core/age_api.c
INNER_SRCS += core/age_task.c
INNER_SRCS += core/age_core.c
INNER_SRCS += core/age_service.c core/age_patch.c core/age_fault.c
INNER_SRCS += core/age_async.c core/age_scheduler.c
INNER_SRCS += core/age_process.c
INNER_SRCS += core/age_xox_auth.c core/age_xox_loader.c
INNER_SRCS += xox/age_xox_image.c xox/age_xox_link.c
INNER_SRCS += core/age_runtime.c
INNER_SRCS += third_party/monocypher/src/monocypher.c
INNER_SRCS += third_party/monocypher/src/optional/monocypher-ed25519.c
INNER_OBJS := $(INNER_SRCS:.S=.o)
INNER_OBJS := $(INNER_OBJS:.c=.o)
INNER_KERNEL_OBJ := kernel_embed.o
KERNEL_STAGE_DIR := .build/$(PLATFORM)
KERNEL_STAGE := $(KERNEL_STAGE_DIR)/kernel
KERNEL_PROFILE ?=
KERNEL_PROFILE_OBJ := $(KERNEL_STAGE_DIR)/kernel_profile_embed.o
KERNEL_ANCHORS ?=
KERNEL_ANCHORS_OBJ := $(KERNEL_STAGE_DIR)/kernel_anchors_embed.o
ifneq ($(strip $(KERNEL_PROFILE)),)
INNER_OBJS += $(KERNEL_PROFILE_OBJ)
endif
ifneq ($(strip $(KERNEL_ANCHORS)),)
INNER_OBJS += $(KERNEL_ANCHORS_OBJ)
endif
PLATFORM_STAMP := .build/platform-config
RUST_MEMORY_MANIFEST := rust/memory/Cargo.toml
RUST_MEMORY_TARGET ?= aarch64-unknown-none
RUST_MEMORY_LIB := rust/memory/target/$(RUST_MEMORY_TARGET)/release/libage_memory.a
RUST_CARGO ?= $(if $(wildcard /usr/local/opt/rustup/bin/cargo),/usr/local/opt/rustup/bin/cargo,cargo)
RUSTC_BIN ?= $(if $(wildcard /usr/local/opt/rustup/bin/rustc),/usr/local/opt/rustup/bin/rustc,rustc)

rust-memory: $(RUST_MEMORY_LIB)

$(RUST_MEMORY_LIB): $(RUST_MEMORY_MANIFEST) rust/memory/src/lib.rs
	RUSTC=$(RUSTC_BIN) $(RUST_CARGO) build --manifest-path $(RUST_MEMORY_MANIFEST) \
			--release --target $(RUST_MEMORY_TARGET)

inner_shell.elf: $(INNER_OBJS) $(RUST_MEMORY_LIB) inner.ld
	$(LD) -nostdlib $(INNER_LDFLAGS) -T inner.ld -o $@ \
		$(INNER_OBJS) \
		$(RUST_MEMORY_LIB)

inner_shell.bin: inner_shell.elf
	$(OBJCOPY) -O binary $< $@

$(KERNEL_STAGE): $(KERNEL_IMAGE)
	mkdir -p $(KERNEL_STAGE_DIR)
	cp $< $@

$(INNER_KERNEL_OBJ): $(KERNEL_STAGE)
	cd $(KERNEL_STAGE_DIR) && $(OBJCOPY) -I binary -O elf64-littleaarch64 \
		--rename-section .data=.kernel.payload,alloc,load,readonly,data,contents \
		kernel $(abspath $@)

$(KERNEL_PROFILE_OBJ): $(KERNEL_PROFILE)
	mkdir -p $(KERNEL_STAGE_DIR)
	cp $< $(KERNEL_STAGE_DIR)/kernel_profile.bin
	cd $(KERNEL_STAGE_DIR) && $(OBJCOPY) -I binary -O elf64-littleaarch64 \
		--rename-section .data=.rodata,alloc,load,readonly,data,contents \
		--redefine-sym _binary_kernel_profile_bin_start=age_embedded_kernel_profile \
		--redefine-sym _binary_kernel_profile_bin_end=age_embedded_kernel_profile_end \
		--redefine-sym _binary_kernel_profile_bin_size=age_embedded_kernel_profile_size \
		kernel_profile.bin $(abspath $@)

$(KERNEL_ANCHORS_OBJ): $(KERNEL_ANCHORS)
	mkdir -p $(KERNEL_STAGE_DIR)
	cp $< $(KERNEL_STAGE_DIR)/kernel_anchors.bin
	cd $(KERNEL_STAGE_DIR) && $(OBJCOPY) -I binary -O elf64-littleaarch64 \
		--rename-section .data=.rodata,alloc,load,readonly,data,contents \
		--redefine-sym _binary_kernel_anchors_bin_start=age_embedded_kernel_anchors \
		--redefine-sym _binary_kernel_anchors_bin_end=age_embedded_kernel_anchors_end \
		--redefine-sym _binary_kernel_anchors_bin_size=age_embedded_kernel_anchors_size \
		kernel_anchors.bin $(abspath $@)

# ============================================================
# Outer shell - ABL Kernel region 0xA8000000
# ============================================================

OUTER_SRCS := outer_header.S outer_main.c
OUTER_OBJS := $(OUTER_SRCS:.S=.o)
OUTER_OBJS := $(OUTER_OBJS:.c=.o)
DEPFILES := $(INNER_OBJS:.o=.d) $(OUTER_OBJS:.o=.d)

.PHONY: FORCE
FORCE:

$(PLATFORM_STAMP): FORCE
	@mkdir -p $(dir $@)
	@printf '%s\n' \
		'PLATFORM=$(PLATFORM)' \
		'KERNEL_IMAGE=$(abspath $(KERNEL_IMAGE))' \
		'KERNEL_BASE_ADDR=$(KERNEL_BASE_ADDR)' \
		'KERNEL_REGION_SIZE=$(KERNEL_REGION_SIZE)' \
		'AGE_LOAD_ADDR=$(AGE_LOAD_ADDR)' \
		'AGE_STAGE_SIZE=$(AGE_STAGE_SIZE)' \
		'AGE_MODULE_HEAP_ADDR=$(AGE_MODULE_HEAP_ADDR)' \
		'AGE_MODULE_HEAP_SIZE=$(AGE_MODULE_HEAP_SIZE)' \
		'AGE_FAILOVER=$(AGE_FAILOVER)' > $@.tmp
	@cmp -s $@.tmp $@ || cp $@.tmp $@
	@rm -f $@.tmp

$(INNER_OBJS) $(OUTER_OBJS): $(PLATFORM_STAMP)

-include $(DEPFILES)

clean:
	rm -f *.o *.elf *.bin $(INNER_OBJS) $(DEPFILES)
	rm -f core/age_arena.o core/age_arena.d \
		core/age_page_pool.o core/age_page_pool.d
	rm -rf .build
	rm -rf rust/memory/target
	$(MAKE) -C examples/xox/minimal clean
	$(MAKE) -C examples/xox/diagnostic clean
	find scripts tests -type d -name __pycache__ -prune -exec rm -rf {} +

outer_shell.elf: $(OUTER_OBJS) outer.ld
	$(LD) -nostdlib $(OUTER_LDFLAGS) -T outer.ld -o $@ $(OUTER_OBJS)

outer_shell.bin: outer_shell.elf
	$(OBJCOPY) -O binary $< $@
	# Pad to 16 KB
	@if [ $$(wc -c < $@) -gt $(OUTER_SIZE) ]; then \
		echo "ERROR: outer shell > 16KB"; exit 1; \
	fi
	@dd if=/dev/zero bs=1 count=$$(( $(OUTER_SIZE) - $$(wc -c < $@) )) 2>/dev/null | \
		cat $@ - > $@.padded && mv $@.padded $@

# ============================================================
# Firmware assembly
# ============================================================

arrogance_firmware.bin: outer_shell.bin inner_shell.bin $(KERNEL_STAGE)
	python3 scripts/make_arrogance_firmware.py \
		--kernel $(KERNEL_STAGE) \
		--kernel-base $(KERNEL_BASE_ADDR) \
		--kernel-window $(MAX_KERNEL_SIZE) \
		--age-addr $(AGE_LOAD_ADDR) \
		--outer outer_shell.bin --inner inner_shell.bin --output $@

unsigned-boot: arrogance_firmware.bin
	@test -n "$(BOOT_TEMPLATE)" || { \
		echo "ERROR: set BOOT_TEMPLATE to an Android boot image v4"; \
		exit 2; \
	}
	python3 scripts/repack_boot_v4.py \
		--template "$(BOOT_TEMPLATE)" \
		--kernel arrogance_firmware.bin \
		--output "$(BOOT_OUTPUT)" $(BOOT_REPACK_FLAGS)

.PHONY: verify
verify: arrogance_firmware.bin
	python3 scripts/verify_arrogance_firmware.py arrogance_firmware.bin \
		--outer outer_shell.bin --inner inner_shell.bin --kernel "$(KERNEL_IMAGE)"

layout-check:
	python3 scripts/analyze_boot_layout.py $(PLATFORM_LAYOUT_ARGS) \
		--kernel-start $(KERNEL_BASE_ADDR) --kernel-size $(KERNEL_REGION_SIZE) \
		--age-start $(AGE_LOAD_ADDR) --age-size $(AGE_STAGE_SIZE) \
		--module-heap-start $(AGE_MODULE_HEAP_ADDR) \
		--module-heap-size $(AGE_MODULE_HEAP_SIZE)

check: verify layout-check
	python3 -m unittest discover -s tests -p 'test_*.py'
