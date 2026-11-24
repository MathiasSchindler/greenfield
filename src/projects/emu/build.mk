.PHONY: emu emu-check emu-fixture emu-bench emu-tiny64os-check emu-alpine-check emu-alpine-bench \
	emu-alpine-userspace-check emu-alpine-qemu-userspace-check emu-alpine-apic-check emu-alpine-login-check \
	emu-alpine-platform-check emu-alpine-smp-check emu-net-check emu-churn-check emu-differential-check emu-crypto-check emu-smp-check emu-smp-bench

ifeq ($(LTO),0)
EMU_DIR := src/projects/emu
EMU_BIN := $(BUILD)/emu
EMU_TEST := $(BUILD)/emu_check
EMU_OBJECTS := $(addprefix $(BUILD)/emu_,$(addsuffix .o,x86 x86_crypto pc multiboot multiboot2 linux_boot disk net net_host))
EMU_MINI := $(BUILD)/emu_mini_guest.bin
EMU_BENCH_IMAGE := $(BUILD)/emu_bench_guest.bin
EMU_BENCH_PAGES := $(BUILD)/emu_bench_pages.bin
EMU_BENCH_REP := $(BUILD)/emu_bench_rep.bin
EMU_DIFF_IMAGE := $(BUILD)/emu_differential_guest.bin
EMU_CRYPTO_IMAGE := $(BUILD)/emu_crypto_guest.bin
EMU_SMALL_INITRD := $(BUILD)/emu_alpine_init.cpio
EMU_SMP_INITRD := $(BUILD)/emu_alpine_smp_bench.cpio

$(BUILD)/emu_%.o: $(EMU_DIR)/%.c $(EMU_DIR)/x86.h $(EMU_DIR)/x86_crypto.h $(EMU_DIR)/pc.h $(HEADERS) $(EMU_DIR)/build.mk Makefile | $(BUILD)
	$(CC) $(CFLAGS) -c $< -o $@

$(EMU_BIN): $(BUILD)/emu_main.o $(EMU_OBJECTS) $(SHARED) $(BUILD)/io_$(OS).o $(LINKER)
	$(DOCS_LINK)

$(EMU_TEST): $(BUILD)/emu_check.o $(EMU_OBJECTS) $(SHARED) $(LINKER)
	$(DOCS_LINK)

$(BUILD)/emu_alpine_init.o: $(EMU_DIR)/tests/alpine-init.S | $(BUILD)
	$(CC) --target=x86_64-unknown-linux-gnu -c $< -o $@

$(BUILD)/emu_alpine_init: $(BUILD)/emu_alpine_init.o
	$(LD) -m elf_x86_64 -static --no-undefined -z noexecstack -e _start $< -o $@

$(EMU_SMALL_INITRD): $(BUILD)/emu_alpine_init $(EMU_DIR)/tests/make-initramfs.mjs
	node $(EMU_DIR)/tests/make-initramfs.mjs "$<" "$@"

$(BUILD)/emu_alpine_smp_bench.o: $(EMU_DIR)/tests/alpine-smp-bench.S | $(BUILD)
	$(CC) --target=x86_64-unknown-linux-gnu -c $< -o $@

$(BUILD)/emu_alpine_smp_bench: $(BUILD)/emu_alpine_smp_bench.o
	$(LD) -m elf_x86_64 -static --no-undefined -z noexecstack -e _start $< -o $@

$(EMU_SMP_INITRD): $(BUILD)/emu_alpine_smp_bench $(EMU_DIR)/tests/make-initramfs.mjs
	node $(EMU_DIR)/tests/make-initramfs.mjs "$<" "$@"

$(BUILD)/emu_mini_guest.o: $(EMU_DIR)/tests/mini-guest.S | $(BUILD)
	$(CC) --target=x86_64-unknown-none-elf -c $< -o $@

$(BUILD)/emu_bench_guest.o: $(EMU_DIR)/tests/mini-guest.S $(EMU_DIR)/build.mk | $(BUILD)
	$(CC) --target=x86_64-unknown-none-elf -DEMU_BENCH -c $< -o $@

$(BUILD)/emu_bench_pages.o: $(EMU_DIR)/tests/mini-guest.S $(EMU_DIR)/build.mk | $(BUILD)
	$(CC) --target=x86_64-unknown-none-elf -DEMU_BENCH_PAGES -c $< -o $@

$(BUILD)/emu_bench_rep.o: $(EMU_DIR)/tests/mini-guest.S $(EMU_DIR)/build.mk | $(BUILD)
	$(CC) --target=x86_64-unknown-none-elf -DEMU_BENCH_REP -c $< -o $@

$(BUILD)/emu_differential_guest.o: $(EMU_DIR)/tests/mini-guest.S $(EMU_DIR)/tests/differential.inc $(EMU_DIR)/build.mk | $(BUILD)
	$(CC) --target=x86_64-unknown-none-elf -DEMU_DIFFERENTIAL -c $< -o $@

$(BUILD)/emu_crypto_guest.o: $(EMU_DIR)/tests/mini-guest.S $(EMU_DIR)/tests/crypto.inc $(EMU_DIR)/build.mk | $(BUILD)
	$(CC) --target=x86_64-unknown-none-elf -DEMU_CRYPTO -c $< -o $@

$(EMU_MINI) $(EMU_BENCH_IMAGE) $(EMU_BENCH_PAGES) $(EMU_BENCH_REP) $(EMU_DIFF_IMAGE) $(EMU_CRYPTO_IMAGE): %.bin: %.o $(EMU_DIR)/build.mk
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
	@output=$$("$(TIMEOUT)" 10 "$(EMU_BIN)" "$(EMU_MINI)" --until-serial 'x86-64') && test "$$output" = 'mini-guest: x86-64'
	@echo 'PASS: standalone Multiboot fixture'
	sh "$(EMU_DIR)/tests/check-differential.sh" "$(EMU_BIN)" "$(EMU_DIFF_IMAGE)" "$(TIMEOUT)"

EMU_QEMU ?= qemu-system-x86_64
emu-crypto-check: emu $(EMU_CRYPTO_IMAGE)
	sh "$(EMU_DIR)/tests/check-crypto.sh" "$(EMU_BIN)" "$(EMU_CRYPTO_IMAGE)" "$(TIMEOUT)" "$(EMU_QEMU)"

emu-differential-check: emu $(EMU_DIFF_IMAGE)
	sh "$(EMU_DIR)/tests/check-differential.sh" "$(EMU_BIN)" "$(EMU_DIFF_IMAGE)" "$(TIMEOUT)" "$(EMU_QEMU)"

emu-smp-check: emu
	$(MAKE) kernel KERNEL_BOOT=multiboot BOOT_TIMING=0 KERNEL_GND=0 KERNEL_NET_TX_FAULT=0
	sh "$(EMU_DIR)/tests/check-smp.sh" "$(EMU_BIN)" build/kernel/x86_64/kernel.bin "$(TIMEOUT)"
	node "$(EMU_DIR)/tests/check-stdin.mjs" "$(EMU_BIN)" build/kernel/x86_64/kernel.bin --cpus 2

SCHEDBENCH_RUNS ?= 3
SCHEDBENCH_WORK ?= 8000000
SCHEDBENCH_ENGINE ?= both
.PHONY: kernel-schedbench
kernel-schedbench: emu
	$(MAKE) kernel KERNEL_BOOT=multiboot BOOT_TIMING=0 KERNEL_GND=0 KERNEL_NET_TX_FAULT=0 KERNEL_AP_READY=0
	$(MAKE) kernel KERNEL_BOOT=multiboot BOOT_TIMING=0 KERNEL_GND=0 KERNEL_NET_TX_FAULT=0 KERNEL_AP_READY=1
	node src/projects/kernel/tests/schedbench.mjs "$(SCHEDBENCH_RUNS)" "$(SCHEDBENCH_WORK)" \
		"$(SCHEDBENCH_ENGINE)" "$(SCHEDBENCH_RESULTS)" "$(EMU_BIN)" "$(EMU_QEMU)" \
		build/kernel/x86_64/kernel.bin build/kernel/x86_64/ap-ready/kernel.bin

emu-net-check: emu
	$(MAKE) kernel KERNEL_BOOT=multiboot BOOT_TIMING=0 KERNEL_GND=0 KERNEL_NET_TX_FAULT=0
	node "$(EMU_DIR)/tests/check-net.mjs" "$(EMU_BIN)" build/kernel/x86_64/kernel.bin

emu-churn-check: emu
	$(MAKE) kernel-churn-check KERNEL_CHURN_EMU="$(abspath $(EMU_BIN))" KERNEL_BOOT=multiboot \
		BOOT_TIMING=0 KERNEL_GND=0 KERNEL_NET_TX_FAULT=0 KERNEL_TIMEOUT=$(or $(KERNEL_TIMEOUT),45)

EMU_BENCH_RUNS ?= 15
emu-bench: emu $(EMU_BENCH_IMAGE) $(EMU_BENCH_PAGES) $(EMU_BENCH_REP)
	$(MAKE) kernel KERNEL_BOOT=multiboot BOOT_TIMING=0 KERNEL_GND=0 KERNEL_NET_TX_FAULT=0
	node "$(EMU_DIR)/tests/bench.mjs" "$(EMU_BENCH_RUNS)" "$(EMU_BIN)" \
		build/kernel/x86_64/kernel.bin "$(EMU_BENCH_IMAGE)" "$(EMU_BENCH_PAGES)" "$(EMU_BENCH_REP)" $(if $(EMU_BASELINE),"$(EMU_BASELINE)")

EMU_TINY_ISO ?= data/emu/tiny64os-v0.1.0.iso
emu-tiny64os-check: emu
	EMU_NM="$(NM)" sh "$(EMU_DIR)/tests/check-tiny64os.sh" "$(EMU_BIN)" "$(EMU_TINY_ISO)" "$(TIMEOUT)"

EMU_ALPINE_ISO ?= data/emu/alpine-virt-3.24.4-x86_64.iso
EMU_ALPINE_RAM ?= 256
EMU_ALPINE_RUNS ?= 3
emu-alpine-check: emu
	sh "$(EMU_DIR)/tests/check-alpine.sh" "$(EMU_BIN)" "$(EMU_ALPINE_ISO)" "$(TIMEOUT)" "$(EMU_ALPINE_RAM)"
emu-alpine-userspace-check: emu $(EMU_SMALL_INITRD)
	sh "$(EMU_DIR)/tests/check-alpine.sh" "$(EMU_BIN)" "$(EMU_ALPINE_ISO)" "$(TIMEOUT)" "$(EMU_ALPINE_RAM)" \
		--userspace "$(EMU_SMALL_INITRD)"
emu-alpine-qemu-userspace-check: $(EMU_SMALL_INITRD)
	sh "$(EMU_DIR)/tests/check-alpine.sh" "$(EMU_QEMU)" "$(EMU_ALPINE_ISO)" "$(TIMEOUT)" "$(EMU_ALPINE_RAM)" \
		--qemu-userspace "$(EMU_SMALL_INITRD)"
emu-alpine-apic-check: emu $(EMU_SMALL_INITRD)
	sh "$(EMU_DIR)/tests/check-alpine.sh" "$(EMU_BIN)" "$(EMU_ALPINE_ISO)" "$(TIMEOUT)" "$(EMU_ALPINE_RAM)" \
		--apic-userspace "$(EMU_SMALL_INITRD)"
emu-alpine-login-check: emu
	sh "$(EMU_DIR)/tests/check-alpine.sh" "$(EMU_BIN)" "$(EMU_ALPINE_ISO)" "$(TIMEOUT)" "$(EMU_ALPINE_RAM)" --login
emu-alpine-platform-check: emu
	sh "$(EMU_DIR)/tests/check-alpine.sh" "$(EMU_BIN)" "$(EMU_ALPINE_ISO)" "$(TIMEOUT)" "$(EMU_ALPINE_RAM)" --platform
emu-alpine-smp-check: emu
	sh "$(EMU_DIR)/tests/check-alpine.sh" "$(EMU_BIN)" "$(EMU_ALPINE_ISO)" "$(TIMEOUT)" "$(EMU_ALPINE_RAM)" --platform 4
EMU_SMP_RUNS ?= 3
EMU_SMP_HOST_WORKERS ?= 0
emu-smp-bench: emu $(EMU_SMP_INITRD)
	sh "$(EMU_DIR)/tests/check-alpine.sh" "$(EMU_BIN)" "$(EMU_ALPINE_ISO)" "$(TIMEOUT)" "$(EMU_ALPINE_RAM)" \
		--smp-bench "$(EMU_SMP_INITRD)" "$(EMU_SMP_RUNS)" "$(EMU_SMP_HOST_WORKERS)"
emu-alpine-bench: emu
	sh "$(EMU_DIR)/tests/check-alpine.sh" "$(EMU_BIN)" "$(EMU_ALPINE_ISO)" "$(TIMEOUT)" "$(EMU_ALPINE_RAM)" \
		--bench "$(EMU_ALPINE_RUNS)" $(if $(EMU_BASELINE),"$(EMU_BASELINE)")
else
emu emu-check emu-fixture emu-bench emu-tiny64os-check emu-alpine-check emu-alpine-bench \
emu-alpine-userspace-check emu-alpine-qemu-userspace-check emu-alpine-apic-check emu-alpine-login-check \
emu-alpine-platform-check emu-alpine-smp-check emu-net-check emu-churn-check emu-differential-check emu-crypto-check emu-smp-check emu-smp-bench:
	@echo '$@ currently requires LTO=0.' >&2; exit 2
endif
