.PHONY: emu emu-check emu-fixture emu-bench emu-tiny64os-check emu-differential-check

ifeq ($(LTO),0)
EMU_DIR := src/projects/emu
EMU_BIN := $(BUILD)/emu
EMU_TEST := $(BUILD)/emu_check
EMU_OBJECTS := $(addprefix $(BUILD)/emu_,$(addsuffix .o,x86 pc multiboot multiboot2))
EMU_MINI := $(BUILD)/emu_mini_guest.bin
EMU_BENCH_IMAGE := $(BUILD)/emu_bench_guest.bin
EMU_BENCH_PAGES := $(BUILD)/emu_bench_pages.bin
EMU_DIFF_IMAGE := $(BUILD)/emu_differential_guest.bin

$(BUILD)/emu_%.o: $(EMU_DIR)/%.c $(EMU_DIR)/x86.h $(EMU_DIR)/pc.h $(HEADERS) $(EMU_DIR)/build.mk Makefile | $(BUILD)
	$(CC) $(CFLAGS) -c $< -o $@

$(EMU_BIN): $(BUILD)/emu_main.o $(EMU_OBJECTS) $(SHARED) $(BUILD)/io_$(OS).o $(LINKER)
	$(DOCS_LINK)

$(EMU_TEST): $(BUILD)/emu_check.o $(EMU_OBJECTS) $(SHARED) $(LINKER)
	$(DOCS_LINK)

$(BUILD)/emu_mini_guest.o: $(EMU_DIR)/tests/mini-guest.S | $(BUILD)
	$(CC) --target=x86_64-unknown-none-elf -c $< -o $@

$(BUILD)/emu_bench_guest.o: $(EMU_DIR)/tests/mini-guest.S $(EMU_DIR)/build.mk | $(BUILD)
	$(CC) --target=x86_64-unknown-none-elf -DEMU_BENCH -c $< -o $@

$(BUILD)/emu_bench_pages.o: $(EMU_DIR)/tests/mini-guest.S $(EMU_DIR)/build.mk | $(BUILD)
	$(CC) --target=x86_64-unknown-none-elf -DEMU_BENCH_PAGES -c $< -o $@

$(BUILD)/emu_differential_guest.o: $(EMU_DIR)/tests/mini-guest.S $(EMU_DIR)/tests/differential.inc $(EMU_DIR)/build.mk | $(BUILD)
	$(CC) --target=x86_64-unknown-none-elf -DEMU_DIFFERENTIAL -c $< -o $@

$(EMU_MINI) $(EMU_BENCH_IMAGE) $(EMU_BENCH_PAGES) $(EMU_DIFF_IMAGE): %.bin: %.o $(EMU_DIR)/build.mk
	$(LD) -m elf_x86_64 --no-undefined --image-base=0x100000 -Ttext=0x100000 --entry=entry --oformat=binary $< -o $@

emu-fixture: $(EMU_MINI)
	mkdir -p data/emu
	cp "$(EMU_MINI)" data/emu/mini-guest.bin.tmp && mv data/emu/mini-guest.bin.tmp data/emu/mini-guest.bin

emu: $(EMU_BIN)
	$(DOCS_AUDIT) "$(EMU_BIN)"

TIMEOUT ?= timeout
emu-check: emu $(EMU_TEST) $(EMU_MINI) $(EMU_DIFF_IMAGE)
	$(DOCS_AUDIT) "$(EMU_TEST)"
	WORKERS=1 "$(TIMEOUT)" 15 "$(EMU_TEST)"
	WORKERS=4 "$(TIMEOUT)" 15 "$(EMU_TEST)"
	$(MAKE) kernel KERNEL_BOOT=multiboot BOOT_TIMING=0 KERNEL_GND=0 KERNEL_NET_TX_FAULT=0
	EMU_NM="$(NM)" sh "$(EMU_DIR)/check-boot.sh" "$(EMU_BIN)" build/kernel/x86_64 "$(TIMEOUT)"
	node "$(EMU_DIR)/tests/check-stdin.mjs" "$(EMU_BIN)" build/kernel/x86_64/kernel.bin
	@output=$$("$(TIMEOUT)" 10 "$(EMU_BIN)" "$(EMU_MINI)") && test "$$output" = 'mini-guest: x86-64 ok'
	@echo 'PASS: standalone Multiboot fixture'
	sh "$(EMU_DIR)/tests/check-differential.sh" "$(EMU_BIN)" "$(EMU_DIFF_IMAGE)" "$(TIMEOUT)"

EMU_QEMU ?= qemu-system-x86_64
emu-differential-check: emu $(EMU_DIFF_IMAGE)
	sh "$(EMU_DIR)/tests/check-differential.sh" "$(EMU_BIN)" "$(EMU_DIFF_IMAGE)" "$(TIMEOUT)" "$(EMU_QEMU)"

EMU_BENCH_RUNS ?= 15
emu-bench: emu $(EMU_BENCH_IMAGE) $(EMU_BENCH_PAGES)
	$(MAKE) kernel KERNEL_BOOT=multiboot BOOT_TIMING=0 KERNEL_GND=0 KERNEL_NET_TX_FAULT=0
	node "$(EMU_DIR)/tests/bench.mjs" "$(EMU_BENCH_RUNS)" "$(EMU_BIN)" \
		build/kernel/x86_64/kernel.bin "$(EMU_BENCH_IMAGE)" "$(EMU_BENCH_PAGES)" $(if $(EMU_BASELINE),"$(EMU_BASELINE)")

EMU_TINY_ISO ?= data/emu/tiny64os-v0.1.0.iso
emu-tiny64os-check: emu
	EMU_NM="$(NM)" sh "$(EMU_DIR)/tests/check-tiny64os.sh" "$(EMU_BIN)" "$(EMU_TINY_ISO)" "$(TIMEOUT)"
else
emu emu-check emu-fixture emu-bench emu-tiny64os-check emu-differential-check:
	@echo '$@ currently requires LTO=0.' >&2; exit 2
endif
