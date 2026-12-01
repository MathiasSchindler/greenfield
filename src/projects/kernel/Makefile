CC := clang
LD := ld.lld
OBJCOPY := llvm-objcopy
QEMU ?= qemu-system-x86_64
QEMU_DISPLAY ?= none
TIMEOUT ?= timeout
KERNEL_TIMEOUT ?= 15
KERNEL_RUN_TIMEOUT ?= 0
KERNEL_BOOT_RUNS ?= 20
KERNEL_BOOT_RESULTS ?=
KERNEL_DOCS_PORT ?= 18443
KERNEL_DOCS_BENCH ?= 0
KERNEL_DOCS_BENCH_TRACE ?= 0
KERNEL_NET_TX_FAULT ?= 0
KERNEL_NET_WAKE_FIFO ?= 0
KERNEL_BLOCK_BUSY_POLL ?= 0
KERNEL_VM_BKL ?= 0
KERNEL_NETWORK ?= off
KERNEL_CPUS ?= 1
KERNEL_THREADS ?= 1
KERNEL_PROFILE ?=
ifneq ($(KERNEL_PROFILE),)
ifneq ($(KERNEL_PROFILE),lenovo)
ifneq ($(KERNEL_PROFILE),lenovo-amdvi)
$(error KERNEL_PROFILE must be lenovo or lenovo-amdvi)
endif
endif
KERNEL_BOOT ?= uefi
KERNEL_UEFI_LENOVO_XHCI ?= 1
KERNEL_UEFI_RTL8168_NET ?= 1
KERNEL_UEFI_AMDVI ?= $(if $(filter lenovo-amdvi,$(KERNEL_PROFILE)),1,0)
KERNEL_FAST_BOOT ?= $(KERNEL_UEFI_AMDVI)
endif
KERNEL_BOOT ?= multiboot
KERNEL_GND ?= 0
KERNEL_MINECRAFT ?= 0
KERNEL_MINECRAFT_PORT ?= 25565
KERNEL_BLOCK_TEST ?= 0
KERNEL_DOCS_NVME ?= $(if $(filter nvme,$(KERNEL_BLOCK_TEST)),1,0)
KERNEL_SMP_TEST ?= 0
KERNEL_DOCS_TLS ?= 0
KERNEL_DOCS_AES ?= 0
KERNEL_AP_READY ?= 0
KERNEL_FAST_BOOT ?= 0
KERNEL_BOOT_TRACE ?= 0
KERNEL_TCP_CLOSE_RESERVE ?= 0
KERNEL_TCP_LARGE_POOLS ?= 0
ifneq ($(KERNEL_TCP_LARGE_POOLS),0)
ifneq ($(KERNEL_TCP_LARGE_POOLS),1)
$(error KERNEL_TCP_LARGE_POOLS must be 0 or 1)
endif
endif
KERNEL_TCP_FAST_START ?= 0
KERNEL_TCP_FAIR_TX ?= 0
KERNEL_TCP_DIRECT_RX ?= 0
KERNEL_DOCS_TLS_TX_LOAN ?= 0
KERNEL_GND_PORT ?= 18084
KERNEL_GND_RAM ?= 2G
KERNEL_UEFI_LENOVO_XHCI ?= 0
KERNEL_UEFI_RTL8168_TEST ?= 0
KERNEL_UEFI_RTL815X_TEST ?= 0
KERNEL_EMU_RTL8152 ?= 0
KERNEL_EMU_RTL8153_NET ?= 0
ifneq ($(KERNEL_EMU_RTL8153_NET),0)
ifneq ($(KERNEL_BOOT):$(KERNEL_EMU_RTL8152):$(KERNEL_EMU_RTL8153_NET),multiboot:0:1)
$(error KERNEL_EMU_RTL8153_NET=1 requires Multiboot without KERNEL_EMU_RTL8152)
endif
endif
ifneq ($(KERNEL_EMU_RTL8152),0)
ifneq ($(KERNEL_BOOT):$(KERNEL_EMU_RTL8152),multiboot:1)
$(error KERNEL_EMU_RTL8152=1 requires Multiboot)
endif
endif
KERNEL_UEFI_RTL8168_NET ?= 0
KERNEL_RTL8168_MSI ?= 0
KERNEL_RTL8168_RX_BATCH ?= 0
KERNEL_RTL8168_RX_LOAN ?= 0
KERNEL_RTL8168_TX_SG ?= 0
KERNEL_UEFI_AMDVI ?= 0
ifneq ($(KERNEL_BLOCK_TEST),0)
ifeq ($(filter $(KERNEL_BLOCK_TEST),1 nvme),)
$(error KERNEL_BLOCK_TEST must be 0, 1, or nvme)
endif
ifneq ($(KERNEL_GND):$(KERNEL_DOCS_TLS),0:0)
$(error block tests cannot use GND or Docs TLS)
endif
ifeq ($(KERNEL_BLOCK_TEST),1)
ifneq ($(KERNEL_BOOT):$(KERNEL_DOCS_NVME),multiboot:0)
$(error the VirtIO block test requires Multiboot without Docs NVMe)
endif
else
ifneq ($(KERNEL_DOCS_NVME),1)
$(error the NVMe block test requires KERNEL_DOCS_NVME=1)
endif
endif
endif
ifneq ($(KERNEL_DOCS_NVME),0)
ifneq ($(KERNEL_DOCS_NVME):$(KERNEL_GND):$(KERNEL_DOCS_TLS),1:0:0)
$(error Docs NVMe requires KERNEL_DOCS_NVME=1 without GND or Docs TLS)
endif
endif
ifneq ($(KERNEL_RTL8168_TX_SG),0)
ifneq ($(KERNEL_DOCS_BENCH_TRACE):$(KERNEL_UEFI_AMDVI):$(KERNEL_RTL8168_TX_SG),1:0:1)
$(error KERNEL_RTL8168_TX_SG=1 requires the traced Docs benchmark without guest AMD-Vi)
endif
endif
ifneq ($(KERNEL_RTL8168_RX_LOAN),0)
ifneq ($(KERNEL_DOCS_BENCH_TRACE):$(KERNEL_RTL8168_RX_LOAN),1:1)
$(error KERNEL_RTL8168_RX_LOAN=1 requires the traced Docs benchmark)
endif
endif
ifneq ($(KERNEL_DOCS_BENCH_TRACE),0)
ifneq ($(KERNEL_DOCS_BENCH):$(KERNEL_RTL8168_MSI):$(KERNEL_DOCS_BENCH_TRACE),1:1:1)
$(error KERNEL_DOCS_BENCH_TRACE=1 requires the MSI Docs benchmark image)
endif
endif
ifneq ($(KERNEL_DOCS_BENCH),0)
ifneq ($(KERNEL_UEFI_RTL8168_NET):$(KERNEL_GND):$(KERNEL_DOCS_BENCH),1:0:1)
$(error KERNEL_DOCS_BENCH=1 requires the Lenovo UEFI RTL8168 Docs profile)
endif
endif
ifneq ($(KERNEL_RTL8168_RX_BATCH),0)
ifneq ($(KERNEL_RTL8168_MSI):$(KERNEL_RTL8168_RX_BATCH),1:1)
$(error KERNEL_RTL8168_RX_BATCH=1 requires KERNEL_RTL8168_MSI=1)
endif
endif
ifneq ($(KERNEL_RTL8168_MSI),0)
ifneq ($(KERNEL_UEFI_RTL8168_NET):$(KERNEL_RTL8168_MSI),1:1)
$(error KERNEL_RTL8168_MSI=1 requires the Lenovo UEFI RTL8168 network profile)
endif
endif
ifneq ($(KERNEL_UEFI_RTL815X_TEST),0)
ifneq ($(KERNEL_BOOT):$(KERNEL_UEFI_LENOVO_XHCI):$(KERNEL_UEFI_RTL815X_TEST),uefi:0:1)
$(error KERNEL_UEFI_RTL815X_TEST=1 requires the QEMU UEFI profile)
endif
endif
ifneq ($(KERNEL_UEFI_AMDVI),0)
ifneq ($(KERNEL_UEFI_AMDVI):$(KERNEL_UEFI_RTL8168_NET),1:1)
$(error KERNEL_UEFI_AMDVI=1 requires the Lenovo UEFI RTL8168 network profile)
endif
endif
ifneq ($(KERNEL_UEFI_RTL8168_NET),0)
ifneq ($(KERNEL_BOOT):$(KERNEL_UEFI_LENOVO_XHCI):$(KERNEL_UEFI_RTL8168_TEST):$(KERNEL_UEFI_RTL8168_NET),uefi:1:0:1)
$(error KERNEL_UEFI_RTL8168_NET=1 requires Lenovo UEFI without the RTL8168 packet-test build)
endif
endif
ifneq ($(KERNEL_UEFI_RTL8168_TEST),0)
ifneq ($(KERNEL_UEFI_RTL8168_TEST),1)
$(error KERNEL_UEFI_RTL8168_TEST must be 0 or 1)
endif
ifneq ($(KERNEL_BOOT):$(KERNEL_UEFI_RTL8168_TEST),uefi:1)
$(error KERNEL_UEFI_RTL8168_TEST=1 requires UEFI)
endif
endif
ifneq ($(words $(filter 0 1,$(KERNEL_UEFI_LENOVO_XHCI))),1)
$(error KERNEL_UEFI_LENOVO_XHCI must be 0 or 1)
endif
ifneq ($(words $(KERNEL_UEFI_LENOVO_XHCI)),1)
$(error KERNEL_UEFI_LENOVO_XHCI must be a single number)
endif
ifeq ($(KERNEL_UEFI_LENOVO_XHCI),1)
ifneq ($(KERNEL_BOOT),uefi)
$(error KERNEL_UEFI_LENOVO_XHCI=1 requires UEFI)
endif
endif
ifeq ($(KERNEL_GND),1)
ifneq ($(KERNEL_BOOT),multiboot)
$(error KERNEL_GND=1 requires Multiboot)
endif
endif
ifneq ($(KERNEL_DOCS_TLS),0)
ifneq ($(KERNEL_DOCS_TLS),1)
$(error KERNEL_DOCS_TLS must be 0 or 1)
endif
ifneq ($(KERNEL_BOOT):$(KERNEL_GND),multiboot:0)
$(error KERNEL_DOCS_TLS requires the Multiboot Docs profile)
endif
endif
ifneq ($(KERNEL_DOCS_AES),0)
ifneq ($(KERNEL_DOCS_AES):$(KERNEL_DOCS_TLS),1:1)
$(error KERNEL_DOCS_AES=1 requires KERNEL_DOCS_TLS=1)
endif
endif
ifneq ($(KERNEL_DOCS_TLS_TX_LOAN),0)
ifneq ($(KERNEL_DOCS_TLS):$(KERNEL_DOCS_TLS_TX_LOAN),1:1)
$(error KERNEL_DOCS_TLS_TX_LOAN=1 requires KERNEL_DOCS_TLS=1)
endif
endif
ifneq ($(KERNEL_TCP_FAIR_TX),0)
ifneq ($(KERNEL_TCP_FAIR_TX),1)
$(error KERNEL_TCP_FAIR_TX must be 0 or 1)
endif
endif
ifneq ($(KERNEL_TCP_DIRECT_RX),0)
ifneq ($(KERNEL_TCP_DIRECT_RX),1)
$(error KERNEL_TCP_DIRECT_RX must be 0 or 1)
endif
endif
ifeq ($(KERNEL_BOOT),uefi)
EFI_DIR ?= $(dir $(shell command -v "$(QEMU)"))../share/qemu
KERNEL_UEFI_FAULT ?= 0
ifeq ($(filter 0 1 trap,$(KERNEL_UEFI_FAULT)),)
$(error KERNEL_UEFI_FAULT must be 0, 1 or trap)
endif
ifneq ($(words $(KERNEL_UEFI_FAULT)),1)
$(error KERNEL_UEFI_FAULT must have a single value)
endif
else ifneq ($(KERNEL_BOOT),multiboot)
$(error KERNEL_BOOT must be multiboot or uefi)
endif
ifeq ($(filter 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16,$(KERNEL_CPUS)),)
$(error KERNEL_CPUS must be in 1..16)
endif
ifneq ($(words $(KERNEL_CPUS)),1)
$(error KERNEL_CPUS must be a single number)
endif
ifneq ($(KERNEL_THREADS),1)
ifneq ($(KERNEL_THREADS),2)
$(error KERNEL_THREADS must be 1 or 2)
endif
ifeq ($(filter 2 4 6 8 10 12 14 16,$(KERNEL_CPUS)),)
$(error KERNEL_THREADS=2 requires an even KERNEL_CPUS)
endif
endif
KERNEL_CORES := $(shell expr $(KERNEL_CPUS) / $(KERNEL_THREADS))
ifneq ($(KERNEL_AP_READY),0)
ifneq ($(KERNEL_AP_READY),1)
$(error KERNEL_AP_READY must be 0 or 1)
endif
endif
ifneq ($(KERNEL_FAST_BOOT),0)
ifneq ($(KERNEL_FAST_BOOT),1)
$(error KERNEL_FAST_BOOT must be 0 or 1)
endif
endif
ifneq ($(KERNEL_BOOT_TRACE),0)
ifneq ($(KERNEL_BOOT_TRACE):$(KERNEL_BOOT),1:uefi)
$(error KERNEL_BOOT_TRACE must be 0, or 1 with UEFI)
endif
endif
comma := ,

ifneq ($(KERNEL_TCP_CLOSE_RESERVE),0)
ifneq ($(KERNEL_TCP_CLOSE_RESERVE),1)
$(error KERNEL_TCP_CLOSE_RESERVE must be 0 or 1)
endif
endif
ifneq ($(KERNEL_TCP_FAST_START),0)
ifneq ($(KERNEL_TCP_FAST_START),1)
$(error KERNEL_TCP_FAST_START must be 0 or 1)
endif
endif

ROOT := ../../..
BUILD := $(ROOT)/build/kernel/x86_64$(if $(filter uefi,$(KERNEL_BOOT)),/uefi)$(if $(filter 1,$(KERNEL_UEFI_LENOVO_XHCI)),/lenovo-xhci)$(if $(filter 1,$(BOOT_TIMING)),/boot-timing)$(if $(filter 1,$(KERNEL_UEFI_FAULT)),/fault-test)$(if $(filter trap,$(KERNEL_UEFI_FAULT)),/trap-test)$(if $(filter 1,$(KERNEL_NET_TX_FAULT)),/net-tx-fault-test)$(if $(filter 1,$(KERNEL_GND)),/gnd)
BUILD := $(BUILD)$(if $(filter 1,$(KERNEL_AP_READY)),/ap-ready)
BUILD := $(BUILD)$(if $(filter 1,$(KERNEL_NET_WAKE_FIFO)),/net-wake-fifo)
BUILD := $(BUILD)$(if $(filter 1,$(KERNEL_BLOCK_BUSY_POLL)),/block-busy-poll)
BUILD := $(BUILD)$(if $(filter 1,$(KERNEL_VM_BKL)),/vm-bkl)
BUILD := $(BUILD)$(if $(filter 1,$(KERNEL_SMP_TEST)),/smp-test)
BUILD := $(BUILD)$(if $(filter 1,$(KERNEL_BLOCK_TEST)),/block-test)
BUILD := $(BUILD)$(if $(filter nvme,$(KERNEL_BLOCK_TEST)),/nvme-test)
BUILD := $(BUILD)$(if $(filter nvme,$(KERNEL_BLOCK_TEST)),,$(if $(filter 1,$(KERNEL_DOCS_NVME)),/docs-nvme))
BUILD := $(BUILD)$(if $(filter 1,$(KERNEL_UEFI_RTL8168_TEST)),/rtl8168-test)
BUILD := $(BUILD)$(if $(filter 1,$(KERNEL_UEFI_RTL815X_TEST)),/rtl815x-test)
BUILD := $(BUILD)$(if $(filter 1,$(KERNEL_EMU_RTL8152)),/emu-rtl8152)
BUILD := $(BUILD)$(if $(filter 1,$(KERNEL_EMU_RTL8153_NET)),/emu-rtl8153-net)
BUILD := $(BUILD)$(if $(filter 1,$(KERNEL_UEFI_RTL8168_NET)),/rtl8168-net)
BUILD := $(BUILD)$(if $(filter 1,$(KERNEL_RTL8168_MSI)),/rtl8168-msi)
BUILD := $(BUILD)$(if $(filter 1,$(KERNEL_RTL8168_RX_BATCH)),/rx-batch)
BUILD := $(BUILD)$(if $(filter 1,$(KERNEL_RTL8168_RX_LOAN)),/rx-loan)
BUILD := $(BUILD)$(if $(filter 1,$(KERNEL_RTL8168_TX_SG)),/tx-sg)
BUILD := $(BUILD)$(if $(filter 1,$(KERNEL_UEFI_AMDVI)),/amdvi)
BUILD := $(BUILD)$(if $(filter 1,$(KERNEL_FAST_BOOT)),/fast-boot)
BUILD := $(BUILD)$(if $(filter 1,$(KERNEL_BOOT_TRACE)),/boot-trace)
BUILD := $(BUILD)$(if $(filter 1,$(KERNEL_TCP_CLOSE_RESERVE)),/tcp-close-reserve)
BUILD := $(BUILD)$(if $(filter 1,$(KERNEL_TCP_LARGE_POOLS)),/tcp-large-pools)
BUILD := $(BUILD)$(if $(filter 1,$(KERNEL_TCP_FAST_START)),/tcp-fast-start)
BUILD := $(BUILD)$(if $(filter 1,$(KERNEL_TCP_FAIR_TX)),/tcp-fair-tx)
BUILD := $(BUILD)$(if $(filter 1,$(KERNEL_TCP_DIRECT_RX)),/tcp-direct-rx)
BUILD := $(BUILD)$(if $(filter 1,$(KERNEL_DOCS_TLS)),/docs-tls)
BUILD := $(BUILD)$(if $(filter 1,$(KERNEL_DOCS_AES)),/aes)
BUILD := $(BUILD)$(if $(filter 1,$(KERNEL_DOCS_TLS_TX_LOAN)),/tls-tx-loan)
BUILD := $(BUILD)$(if $(filter 1,$(KERNEL_DOCS_BENCH)),/docs-bench)
BUILD := $(BUILD)$(if $(filter 1,$(KERNEL_DOCS_BENCH_TRACE)),/trace)
BUILD := $(BUILD)$(if $(filter 1,$(KERNEL_MINECRAFT)),/minecraft)
ifneq ($(KERNEL_SSH_DIR),)
BUILD := $(abspath $(KERNEL_SSH_DIR))/$(patsubst $(ROOT)/build/kernel/%,%,$(BUILD))/ssh
endif
TIMING_FLAGS := $(if $(filter 1,$(BOOT_TIMING)),-DBOOT_TIMING)
ELF := $(BUILD)/kernel.elf
IMAGE := $(BUILD)/kernel.bin
OBJECTS := $(addprefix $(BUILD)/,entry.o kernel.o net.o vm.o random.o siphash.o process.o scheduler.o thread.o query.o elf.o ramfs.o pci.o pci_caps.o pci_irq.o virtio_pci.o virtio_net.o rtl8168.o images.o)
ifeq ($(KERNEL_BOOT),uefi)
ELF := $(BUILD)/kernel-uefi.elf
IMAGE := $(BUILD)/esp/EFI/BOOT/BOOTX64.EFI
OBJECTS += $(addprefix $(BUILD)/,acpi.o framebuffer.o xhci.o uefi_platform.o)
OBJECTS += $(if $(filter 1,$(KERNEL_UEFI_RTL815X_TEST)),$(addprefix $(BUILD)/,rtl8152.o rtl8153.o rtl815x.o))
OBJECTS += $(if $(filter 1,$(KERNEL_UEFI_AMDVI)),$(BUILD)/amdvi.o)
KERNEL_FLAGS := -DGREENFIELD_UEFI $(if $(filter 1,$(KERNEL_UEFI_FAULT)),-DUEFI_FAULT_TEST)
KERNEL_FLAGS += $(if $(filter trap,$(KERNEL_UEFI_FAULT)),-DUEFI_TRAP_TEST)
KERNEL_FLAGS += $(if $(filter 1,$(KERNEL_UEFI_LENOVO_XHCI)),-DUEFI_LENOVO_XHCI)
KERNEL_FLAGS += $(if $(filter 1,$(KERNEL_UEFI_RTL8168_TEST)),-DUEFI_RTL8168_TEST)
KERNEL_FLAGS += $(if $(filter 1,$(KERNEL_UEFI_RTL815X_TEST)),-DUEFI_RTL815X_TEST)
KERNEL_FLAGS += $(if $(filter 1,$(KERNEL_UEFI_RTL8168_NET)),-DUEFI_RTL8168_NET)
KERNEL_FLAGS += $(if $(filter 1,$(KERNEL_RTL8168_MSI)),-DUEFI_RTL8168_MSI)
KERNEL_FLAGS += $(if $(filter 1,$(KERNEL_RTL8168_RX_BATCH)),-DUEFI_RTL8168_RX_BATCH)
KERNEL_FLAGS += $(if $(filter 1,$(KERNEL_RTL8168_RX_LOAN)),-DUEFI_RTL8168_RX_LOAN)
KERNEL_FLAGS += $(if $(filter 1,$(KERNEL_RTL8168_TX_SG)),-DUEFI_RTL8168_TX_SG)
KERNEL_FLAGS += $(if $(filter 1,$(KERNEL_UEFI_AMDVI)),-DUEFI_AMDVI)
KERNEL_FLAGS += $(if $(filter 1,$(KERNEL_BOOT_TRACE)),-DUEFI_BOOT_TRACE)
KERNEL_FLAGS += $(if $(filter 1,$(KERNEL_DOCS_BENCH_TRACE)),-DGREENFIELD_DOCS_BENCH_TRACE)
KERNEL_LINK := --defsym=kernel_load_base=0x2000000 -e uefi_entry
QEMU_BOOT := sh uefi-qemu.sh "$(EFI_DIR)" "$(BUILD)/esp" "$(QEMU)"
KERNEL_XHCI_MSIX ?= on
QEMU_BOOT_ARGS := -device VGA -device qemu-xhci,id=xhci,msi=on,msix=$(KERNEL_XHCI_MSIX) -device usb-kbd,bus=xhci.0,port=2
QEMU_MEMORY := 128M
else
QEMU_BOOT := "$(QEMU)"
QEMU_BOOT_ARGS := -kernel $(IMAGE)
QEMU_MEMORY := 64M
endif
ifeq ($(KERNEL_TCP_LARGE_POOLS),1)
QEMU_MEMORY := 256M
TCP_POOL_FLAGS := -DGREENFIELD_TCP_LARGE_POOLS
endif
ifneq ($(filter 1,$(KERNEL_GND) $(KERNEL_DOCS_TLS) $(KERNEL_BLOCK_TEST) $(KERNEL_DOCS_NVME)),)
OBJECTS += $(BUILD)/dma.o $(BUILD)/$(if $(filter 1,$(KERNEL_DOCS_NVME)),nvme,virtio_blk).o
KERNEL_FLAGS += -DGREENFIELD_BLOCK
endif
KERNEL_FLAGS += $(if $(filter 1 nvme,$(KERNEL_BLOCK_TEST)),-DGREENFIELD_BLOCK_TEST)
KERNEL_FLAGS += $(if $(filter 1,$(KERNEL_BLOCK_BUSY_POLL)),-DGREENFIELD_BLOCK_BUSY_POLL)
KERNEL_FLAGS += $(if $(filter 1,$(KERNEL_VM_BKL)),-DGREENFIELD_VM_BKL)
KERNEL_FLAGS += $(if $(filter 1,$(KERNEL_DOCS_NVME)),-DGREENFIELD_DOCS_NVME)
ifeq ($(KERNEL_GND),1)
KERNEL_FLAGS += -DGREENFIELD_GND
QEMU_MEMORY := $(KERNEL_GND_RAM)
endif
ifeq ($(KERNEL_DOCS_TLS),1)
KERNEL_FLAGS += -DGREENFIELD_DOCS_TLS
endif
KERNEL_FLAGS += $(if $(filter 1,$(KERNEL_AP_READY)),-DGREENFIELD_AP_READY)
KERNEL_FLAGS += $(if $(filter 1,$(KERNEL_SMP_TEST)),-DGREENFIELD_SMP_TEST)
KERNEL_FLAGS += $(if $(KERNEL_SSH_DIR),-DGREENFIELD_SSH)
KERNEL_FLAGS += $(if $(filter 1,$(KERNEL_FAST_BOOT)),-DGREENFIELD_FAST_BOOT)
KERNEL_FLAGS += $(if $(filter 1,$(KERNEL_DOCS_AES)),-DGREENFIELD_DOCS_AES)
USER_SIMD := $(if $(filter 1,$(KERNEL_DOCS_AES) $(KERNEL_MINECRAFT)),-DGREENFIELD_USER_SIMD)
MINECRAFT_DEFINE := $(if $(filter 1,$(KERNEL_MINECRAFT)),-DGREENFIELD_MINECRAFT)
KERNEL_FLAGS += $(USER_SIMD) $(MINECRAFT_DEFINE)
ifeq ($(KERNEL_EMU_RTL8152),1)
OBJECTS += $(addprefix $(BUILD)/,xhci.o rtl8152.o rtl8153.o rtl815x.o)
KERNEL_FLAGS += -DEMU_RTL8152 -DUEFI_RTL815X_TEST
endif
ifeq ($(KERNEL_EMU_RTL8153_NET),1)
OBJECTS += $(addprefix $(BUILD)/,xhci.o rtl8152.o rtl8153.o rtl815x.o)
KERNEL_FLAGS += -DEMU_RTL8153_NET -DUEFI_RTL815X_TEST
endif
BOOT_HEADER := $(ROOT)/src/shared/kernel_boot.h
programs = $(shell awk -F '[(),[:space:]]+' '$$1 == "PROGRAM" && ($(1)) { print $$2 }' programs.inc)
USER_COMMANDS := $(call programs,$$3 == "tool")
NET_COMMANDS := $(call programs,$$3 == "net")
SMP_PROGRAMS := bench_parallel bench_stream smpprobe
SKIP_PROGRAMS := $(if $(filter 1,$(KERNEL_GND)),docs queryprobe queryworker,gnd) $(if $(KERNEL_SSH_DIR),,sshd) \
	$(if $(filter 1,$(KERNEL_SMP_TEST)),,$(SMP_PROGRAMS)) $(if $(filter 1 nvme,$(KERNEL_BLOCK_TEST)),,blockprobe) \
	$(if $(MINECRAFT_DEFINE),,minecraft)
USER_ELFS := $(addprefix $(BUILD)/,$(addsuffix .user.elf,$(filter-out $(SKIP_PROGRAMS),$(call programs,1))))
vpath %.c $(addprefix $(ROOT)/src/userland/,$(USER_COMMANDS) $(NET_COMMANDS))
TARGET := --target=x86_64-unknown-none-elf -march=x86-64
CFLAGS := $(TARGET) -std=c11 -O2 -ffreestanding -fno-builtin -fno-pic \
	-fno-stack-protector -fno-unwind-tables -fno-asynchronous-unwind-tables \
	-mno-red-zone -mgeneral-regs-only -Wall -Wextra -Werror -Wconversion \
	-Wshadow -Wstrict-prototypes -Wframe-larger-than=4096 -Wvla -I. -I$(ROOT)/src/shared
DOCS_AES_CPU := $(if $(filter 1,$(KERNEL_DOCS_AES)),$(comma)+aes$(comma)+ssse3$(comma)+pclmulqdq)
QEMU_CPU ?= qemu64,+rdrand,+smep,+smap,+umip
QEMU_ARGS := -machine q35,accel=tcg -cpu $(QEMU_CPU)$(if $(filter 2,$(KERNEL_THREADS)),$(comma)topoext=on)$(DOCS_AES_CPU) -m $(QEMU_MEMORY) \
	-smp $(KERNEL_CPUS),sockets=1,cores=$(KERNEL_CORES),threads=$(KERNEL_THREADS) -nodefaults \
	-monitor none -nic none -no-reboot \
	-device isa-debug-exit,iobase=0xf4,iosize=4 $(QEMU_BOOT_ARGS)
QEMU_STDIO := -display none -serial stdio
DOCS := $(ROOT)/src/projects/docs
GND := $(ROOT)/src/projects/gnd
SHARED := $(ROOT)/src/shared
GUEST := $(ROOT)/src/system/greenfield
DOCS_ASSETS := $(ROOT)/build/x86_64/release/docs_assets.h
DOCS_COMMON := base memory \
	crypto/aes crypto/aes_gcm crypto/crypto_util crypto/curve25519 crypto/hkdf_sha256 \
	crypto/hmac_sha2 crypto/rsa crypto/sha256 crypto/sha512 \
	tls/tls13 tls/tls13_record tls/tls13_transcript tls/tls13_server
GUEST_TRANSPORT := $(addprefix $(BUILD)/guest/runtime/,os_greenfield.o net_greenfield.o net_ipv6.o tcp_greenfield.o tcp_options.o) $(BUILD)/guest/crypto/siphash.o
GUEST_IO := $(BUILD)/guest/runtime/io_greenfield.o
SMP_RUNTIME := $(addprefix $(BUILD)/guest/,base.o memory.o arch.o threading.o runtime/os_greenfield.o)
DOCS_OBJECTS := $(addprefix $(BUILD)/guest/,$(addsuffix .o,$(DOCS_COMMON) arch server websocket doc)) \
	$(GUEST_TRANSPORT) $(GUEST_IO) $(BUILD)/guest/runtime/docs_start.o
ifeq ($(KERNEL_DOCS_AES),1)
DOCS_OBJECTS += $(BUILD)/guest/aes_x86_64.o
else
DOCS_OBJECTS += $(BUILD)/guest/crypto/aes_portable.o
endif
NET_COMMON := $(addprefix $(BUILD)/guest/,base.o arch.o runtime/dns_greenfield.o) $(GUEST_TRANSPORT)
DOCS_FLAGS := $(filter-out -Wframe-larger-than=4096,$(CFLAGS)) -Wframe-larger-than=32768 \
	-I$(GUEST) -ffunction-sections -fdata-sections -MMD -MP
$(addprefix $(BUILD)/guest/runtime/,docs_start.o os_greenfield.o io_greenfield.o): DOCS_FLAGS += $(if $(filter 1,$(KERNEL_DOCS_TLS)),-DGREENFIELD_DOCS_TLS)
$(addprefix $(BUILD)/guest/runtime/,docs_start.o io_greenfield.o): DOCS_FLAGS += $(if $(filter 1,$(KERNEL_DOCS_NVME)),-DGREENFIELD_DOCS_NVME)
ifeq ($(KERNEL_DOCS_BENCH),1)
DOCS_BENCH_PROFILE := $(if $(filter 1,$(KERNEL_RTL8168_MSI)),msi,polling)$(if $(filter 1,$(KERNEL_RTL8168_RX_BATCH)),-rx-batch)$(if $(filter 1,$(KERNEL_UEFI_AMDVI)),-amdvi)$(if $(filter 1,$(KERNEL_TCP_FAST_START)),-fast-start)
DOCS_BENCH_PROFILE := $(DOCS_BENCH_PROFILE)$(if $(filter 1,$(KERNEL_TCP_FAIR_TX)),-fair-tx)$(if $(filter 1,$(KERNEL_TCP_DIRECT_RX)),-direct-rx)$(if $(filter 1,$(KERNEL_RTL8168_RX_LOAN)),-rx-loan)$(if $(filter 1,$(KERNEL_RTL8168_TX_SG)),-tx-sg)$(if $(filter 1,$(KERNEL_DOCS_BENCH_TRACE)),-trace)
DOCS_BENCH_DEFINE := -DGREENFIELD_DOCS_BENCH_PROFILE='"$(DOCS_BENCH_PROFILE)"' $(if $(filter 1,$(KERNEL_DOCS_BENCH_TRACE)),-DGREENFIELD_DOCS_BENCH_TRACE)
$(BUILD)/guest/runtime/docs_start.o: DOCS_FLAGS += $(DOCS_BENCH_DEFINE)
endif
ifeq ($(KERNEL_DOCS_BENCH_TRACE),1)
$(BUILD)/guest/server.o $(addprefix $(BUILD)/guest/runtime/,io_greenfield.o tcp_greenfield.o): DOCS_FLAGS += -DGREENFIELD_DOCS_BENCH_TRACE
endif
$(BUILD)/guest/runtime/os_greenfield.o: DOCS_FLAGS += $(if $(KERNEL_SSH_DIR),-DGREENFIELD_SSH)
$(BUILD)/guest/runtime/tcp_greenfield.o: DOCS_FLAGS += $(if $(filter 1,$(KERNEL_TCP_CLOSE_RESERVE)),-DGREENFIELD_TCP_CLOSE_RESERVE)
$(BUILD)/guest/runtime/tcp_greenfield.o: DOCS_FLAGS += $(TCP_POOL_FLAGS)
$(BUILD)/guest/runtime/tcp_greenfield.o: DOCS_FLAGS += $(if $(filter 1,$(KERNEL_TCP_FAST_START)),-DGREENFIELD_TCP_FAST_START)
$(BUILD)/guest/runtime/tcp_greenfield.o: DOCS_FLAGS += $(if $(filter 1,$(KERNEL_TCP_FAIR_TX)),-DGREENFIELD_TCP_FAIR_TX)
$(addprefix $(BUILD)/guest/runtime/,tcp_greenfield.o io_greenfield.o): DOCS_FLAGS += $(if $(filter 1,$(KERNEL_TCP_DIRECT_RX)),-DGREENFIELD_TCP_DIRECT_RX)
$(BUILD)/guest/server.o: DOCS_FLAGS += $(if $(filter 1,$(KERNEL_DOCS_TLS_TX_LOAN)),-DGREENFIELD_DOCS_TLS_TX_LOAN)
GND_OBJECTS := $(addprefix $(BUILD)/guest/,$(addsuffix .o,base memory threading arch gnd_start gnd_server gnd_pages gnd_reader gnd_unicode)) $(GUEST_TRANSPORT) $(GUEST_IO)
MINECRAFT := $(ROOT)/src/projects/minecraft
MINECRAFT_OBJECTS := $(addprefix $(BUILD)/guest/minecraft/,$(addsuffix .o,main blocks chat deflate hotbar protocol sky world))
MINECRAFT_RUNTIME := $(addprefix $(BUILD)/guest/,base.o memory.o arch.o) $(GUEST_TRANSPORT)
# MineC uses scalar floating point and its original integer wire encodings.
MINECRAFT_FLAGS := $(filter-out -mgeneral-regs-only -Wconversion,$(DOCS_FLAGS)) -msse2 -mno-avx

include $(ROOT)/src/tools/conformance/scan.mk

.PHONY: conformance-source conformance-symbols
ifeq ($(KERNEL_BOOT),multiboot)
conformance-source: $(DOCS_ASSETS) $(BUILD)/gnd_unicode.h $(BUILD)/gnd_style.h
endif
conformance-source:
	$(call conformance_scan,$(abspath $(filter-out tests/uefi-memory-check.c,$(wildcard *.c *.S drivers/*.c tests/*.c tests/*.S))),$(CFLAGS) $(KERNEL_FLAGS))
ifeq ($(KERNEL_BOOT),multiboot)
	$(call conformance_scan,$(abspath $(wildcard $(ROOT)/src/userland/*/*.c $(ROOT)/src/system/init/*.c $(GUEST)/*.c $(DOCS)/server/*.c $(GND)/*.c)),$(DOCS_FLAGS) -DGREENFIELD_GUEST $(if $(filter 1,$(KERNEL_DOCS_TLS)),-DGREENFIELD_DOCS_TLS) -I$(DOCS)/server -I$(DOCS)/core -I$(dir $(DOCS_ASSETS)) -I$(BUILD))
	$(call conformance_scan,$(abspath $(SHARED)/arch_x86_64.S),$(TARGET))
endif

conformance-symbols: $(BUILD)/docs.user.elf $(BUILD)/echo.user.elf
	@set -eu; tmp=$$(mktemp); trap 'rm -f "$$tmp"' EXIT HUP INT TERM; \
	for app in docs echo; do \
		"$(NM)" --defined-only --format=just-symbols "$(BUILD)/$$app.user.elf" >"$$tmp"; \
		"$(CONFORMANCE)" symbols "$$tmp" "guest-$$app"; \
	done

.DEFAULT_GOAL := kernel
.DELETE_ON_ERROR:
.PHONY: kernel kernel-run kernel-check kernel-net-check kernel-network-check kernel-boot-bench boot-timing-run kernel-docs-check kernel-memory-check
kernel: $(IMAGE)

.PHONY: kernel-ssh-check
kernel-ssh-check:
	+node tests/ssh-check.mjs "$(KERNEL_TIMEOUT)" "$(MAKE)" "$(QEMU)"

.PHONY: kernel-gnd-run kernel-gnd-check
ifeq ($(KERNEL_GND),1)
GND_DISK := $(BUILD)/snapshot.raw
GND_INDEX := $(if $(GND_SNAPSHOT),$(GND_SNAPSHOT),$(ROOT)/build/gnd/gnd.gnd)

kernel-gnd-run: $(IMAGE)
	node tests/gnd-disk.mjs "$(GND_INDEX)" "$(GND_DISK)"
	sh run.sh "$(TIMEOUT)" "$(KERNEL_RUN_TIMEOUT)" "$(QEMU_DISPLAY)" gnd \
		"$(KERNEL_GND_PORT)" $(QEMU_BOOT) $(QEMU_ARGS) \
		-drive "if=none,id=gnddisk,format=raw,readonly=on,file=$(GND_DISK)" \
		-device virtio-blk-pci,drive=gnddisk,disable-legacy=on,num-queues=2

.PHONY: kernel-gnd-latency
kernel-gnd-latency: $(IMAGE)
	@test "$(KERNEL_BOOT)" = multiboot && test -f "$(GND_SNAPSHOT)" || \
		{ echo 'Set GND_SNAPSHOT to a full snapshot and use Multiboot.' >&2; exit 2; }
	@set -eu; tmp=$$(mktemp -d); trap 'rm -f "$$tmp/snapshot.raw"; rmdir "$$tmp"' EXIT; \
		node tests/gnd-disk.mjs "$(GND_SNAPSHOT)" "$$tmp/snapshot.raw"; \
		for loops in 1 2 4; do \
			KERNEL_GND_LATENCY=$$loops node tests/network-churn-check.mjs "$(KERNEL_TIMEOUT)" "$(QEMU)" $(QEMU_ARGS) $(QEMU_STDIO) \
				-drive "if=none,id=gnddisk,format=raw,readonly=on,file=$$tmp/snapshot.raw" \
				-device virtio-blk-pci,drive=gnddisk,disable-legacy=on,num-queues=2; \
		done

kernel-gnd-check: $(IMAGE)
ifeq ($(strip $(GND_SNAPSHOT)),)
	$(MAKE) -C $(ROOT)/src/projects/gnd importer
endif
	node tests/gnd-check.mjs "$(KERNEL_TIMEOUT)" "$(abspath $(ROOT)/build/gnd/gnd-import)" \
		"$(GND_SNAPSHOT)" "$(QEMU)" $(QEMU_ARGS) $(QEMU_STDIO)
else
kernel-gnd-run kernel-gnd-check kernel-gnd-latency:
	@printf '%s\n' 'GND checks require KERNEL_GND=1.' >&2; exit 2
endif

.PHONY: kernel-minecraft-check
ifeq ($(KERNEL_BOOT):$(KERNEL_MINECRAFT),multiboot:1)
kernel-minecraft-check: $(IMAGE)
	PYTHONDONTWRITEBYTECODE=1 python3 $(MINECRAFT)/tests/check.py "$(KERNEL_TIMEOUT)" "$(QEMU)" $(QEMU_ARGS) $(QEMU_STDIO)
else
kernel-minecraft-check:
	@printf '%s\n' 'Minecraft checks require Multiboot and KERNEL_MINECRAFT=1.' >&2; exit 2
endif

kernel-run: $(IMAGE)
ifeq ($(KERNEL_BOOT),uefi)
	@test "$(KERNEL_NETWORK)" = off || { printf '%s\n' 'UEFI bring-up supports only offline boot.' >&2; exit 2; }
	@test "$(QEMU_DISPLAY)" != curses || { printf '%s\n' 'UEFI GOP needs QEMU_DISPLAY=cocoa for visible output on macOS.' >&2; exit 2; }
endif
ifeq ($(KERNEL_DOCS_TLS),1)
	@test "$(KERNEL_NETWORK)" = docs && test -f "$(KERNEL_DOCS_CREDENTIALS)" || { \
		printf '%s\n' 'TLS requires KERNEL_NETWORK=docs and KERNEL_DOCS_CREDENTIALS=/path/to/private.raw.' >&2; exit 2; }
	sh run.sh "$(TIMEOUT)" "$(KERNEL_RUN_TIMEOUT)" "$(QEMU_DISPLAY)" docs-tls \
		"$(KERNEL_DOCS_PORT)" $(QEMU_BOOT) $(QEMU_ARGS) \
		-drive "if=none,id=docscreds,format=raw,readonly=on,file=$(KERNEL_DOCS_CREDENTIALS)" \
		-device virtio-blk-pci,drive=docscreds,disable-legacy=on,num-queues=2
else
ifeq ($(KERNEL_NETWORK),minecraft)
	@test "$(KERNEL_MINECRAFT)" = 1 || { printf '%s\n' 'Minecraft forwarding requires KERNEL_MINECRAFT=1.' >&2; exit 2; }
endif
	sh run.sh "$(TIMEOUT)" "$(KERNEL_RUN_TIMEOUT)" "$(QEMU_DISPLAY)" "$(KERNEL_NETWORK)" \
		"$(if $(filter minecraft,$(KERNEL_NETWORK)),$(KERNEL_MINECRAFT_PORT),$(KERNEL_DOCS_PORT))" $(QEMU_BOOT) $(QEMU_ARGS)
endif

.PHONY: kernel-docs-tls-check kernel-docs-https-bench
ifeq ($(KERNEL_DOCS_TLS),1)
kernel-docs-tls-check: $(IMAGE)
	KERNEL_DOCS_TLS_TX_LOAN=$(KERNEL_DOCS_TLS_TX_LOAN) sh tests/docs-tls-check.sh "$(TIMEOUT)" "$(KERNEL_TIMEOUT)" "$(QEMU)" $(QEMU_ARGS) $(QEMU_STDIO)
kernel-docs-https-bench: $(IMAGE)
	QEMU="$(QEMU)" KERNEL_LOAD_QEMU_CPU="qemu64,+rdrand$(DOCS_AES_CPU)" \
		sh tests/docs-tls-check.sh "$(TIMEOUT)" --load "$(IMAGE)"
else
kernel-docs-tls-check kernel-docs-https-bench:
	@printf '%s\n' 'This check requires KERNEL_DOCS_TLS=1.' >&2; exit 2
endif

kernel-check: $(IMAGE)
ifeq ($(KERNEL_BOOT),uefi)
kernel-check: $(BUILD)/framebuffer-check
ifeq ($(shell uname -s -m),Linux x86_64)
kernel-check: $(BUILD)/uefi-memory-check
endif
	$(BUILD)/framebuffer-check
ifeq ($(shell uname -s -m),Linux x86_64)
	$(BUILD)/uefi-memory-check
endif
	KERNEL_BOOT_TRACE=$(KERNEL_BOOT_TRACE) KERNEL_FAST_BOOT=$(KERNEL_FAST_BOOT) \
		KERNEL_UEFI_RTL8168_NET=$(KERNEL_UEFI_RTL8168_NET) KERNEL_UEFI_AMDVI=$(KERNEL_UEFI_AMDVI) \
		KERNEL_TEST_ELF="$(ELF)" DOCS_BENCH_PROFILE="$(DOCS_BENCH_PROFILE)" \
		node tests/uefi-check.mjs "$(TIMEOUT)" "$(KERNEL_TIMEOUT)" "$(KERNEL_CPUS)" "$(KERNEL_THREADS)" "$(KERNEL_UEFI_FAULT)" $(QEMU_BOOT) $(QEMU_ARGS) $(QEMU_STDIO)
else
	node tests/shell-check.mjs "$(TIMEOUT)" "$(KERNEL_TIMEOUT)" "$(KERNEL_CPUS)" "$(KERNEL_THREADS)" "$(QEMU)" $(QEMU_ARGS) $(QEMU_STDIO)
endif

ifeq ($(KERNEL_BOOT),multiboot)
kernel-memory-check: $(IMAGE)
	node tests/memory-check.mjs "$(KERNEL_TIMEOUT)" "$(QEMU)" $(QEMU_ARGS) $(QEMU_STDIO)

kernel-net-check: $(IMAGE)
	KERNEL_NET_TX_FAULT=$(KERNEL_NET_TX_FAULT) node tests/net-check.mjs "$(KERNEL_TIMEOUT)" "$(QEMU)" $(QEMU_ARGS) $(QEMU_STDIO)

.PHONY: kernel-net-ap-check kernel-net-flow-check
kernel-net-ap-check: $(IMAGE)
	KERNEL_NET_WAKE_FIFO=$(KERNEL_NET_WAKE_FIFO) node tests/net-ap-check.mjs "$(KERNEL_TIMEOUT)" "$(QEMU)" $(QEMU_ARGS) $(QEMU_STDIO)

kernel-net-flow-check: $(IMAGE)
	node tests/net-flow-check.mjs "$(KERNEL_TIMEOUT)" "$(QEMU)" $(QEMU_ARGS) $(QEMU_STDIO)

kernel-network-check: $(IMAGE)
	node tests/network-tools-check.mjs "$(KERNEL_TIMEOUT)" "$(QEMU)" $(QEMU_ARGS) $(QEMU_STDIO)

.PHONY: kernel-churn-check
kernel-churn-check: $(IMAGE)
	KERNEL_TCP_FAST_START=$(KERNEL_TCP_FAST_START) KERNEL_TCP_LARGE_POOLS=$(KERNEL_TCP_LARGE_POOLS) \
		node tests/network-churn-check.mjs "$(KERNEL_TIMEOUT)" \
		$(if $(KERNEL_CHURN_EMU),--emu "$(KERNEL_CHURN_EMU)" "$(IMAGE)","$(QEMU)" $(QEMU_ARGS) $(QEMU_STDIO))

kernel-docs-check: $(IMAGE)
	KERNEL_NET_TX_FAULT=$(KERNEL_NET_TX_FAULT) node tests/docs-check.mjs "$(KERNEL_TIMEOUT)" "$(QEMU)" $(QEMU_ARGS) $(QEMU_STDIO)
else
kernel-net-check kernel-net-ap-check kernel-net-flow-check kernel-network-check kernel-docs-check kernel-memory-check kernel-churn-check:
	@printf '%s\n' 'This check requires KERNEL_BOOT=multiboot.' >&2; exit 2
endif

kernel-boot-bench:
	$(MAKE) KERNEL_PROFILE= KERNEL_BOOT=multiboot BOOT_TIMING=1 boot-timing-run

boot-timing-run: $(IMAGE)
	node tests/boot-bench.mjs "$(KERNEL_BOOT_RUNS)" "$(KERNEL_TIMEOUT)" \
		"$(KERNEL_BOOT_RESULTS)" "$(QEMU)" $(QEMU_ARGS) $(QEMU_STDIO)

$(BUILD):
	mkdir -p $@

$(BUILD)/%.o: %.S Makefile | $(BUILD)
	$(CC) $(TARGET) $(TIMING_FLAGS) $(KERNEL_FLAGS) -c $< -o $@

$(BUILD)/entry.o: cpu_offsets.h

KERNEL_PRIVATE_HEADERS := kernel.h net.h vm.h process.h scheduler.h thread.h query.h cpu.h cpu_offsets.h elf.h $(SHARED)/base.h $(BOOT_HEADER) $(if $(KERNEL_FLAGS),$(SHARED)/uefi_boot.h)

$(BUILD)/kernel.o: kernel.c $(KERNEL_PRIVATE_HEADERS) ramfs.h port.h pci.h drivers/virtio_net.h drivers/rtl8168.h $(SHARED)/rtl8168_info.h $(SHARED)/emu_xhci.h Makefile $(if $(KERNEL_FLAGS),acpi.h framebuffer.h drivers/xhci.h uefi_platform.h $(SHARED)/uefi_boot.h) | $(BUILD)
	$(CC) $(CFLAGS) $(TIMING_FLAGS) $(KERNEL_FLAGS) -c $< -o $@

$(BUILD)/kernel.o: drivers/block.h
$(BUILD)/kernel.o: drivers/amdvi.h

$(BUILD)/dma.o: dma.c dma.h $(KERNEL_PRIVATE_HEADERS) Makefile | $(BUILD)
	$(CC) $(CFLAGS) $(KERNEL_FLAGS) -c $< -o $@

$(BUILD)/virtio_blk.o: drivers/virtio_blk.c drivers/block.h drivers/virtio_pci.h dma.h pci_irq.h pci.h $(KERNEL_PRIVATE_HEADERS) port.h Makefile | $(BUILD)
	$(CC) $(CFLAGS) $(KERNEL_FLAGS) -c $< -o $@

$(BUILD)/nvme.o: drivers/nvme.c drivers/block.h dma.h pci_irq.h pci.h $(KERNEL_PRIVATE_HEADERS) Makefile | $(BUILD)
	$(CC) $(CFLAGS) $(KERNEL_FLAGS) -c $< -o $@

$(BUILD)/net.o: net.c $(KERNEL_PRIVATE_HEADERS) drivers/virtio_net.h drivers/rtl8168.h $(SHARED)/crypto/siphash.h port.h Makefile | $(BUILD)
	$(CC) $(CFLAGS) $(KERNEL_FLAGS) -c $< -o $@

$(BUILD)/net.o: $(if $(filter 1,$(KERNEL_EMU_RTL8153_NET)),drivers/rtl815x.h drivers/xhci.h $(SHARED)/emu_xhci.h)
$(BUILD)/vm.o: vm.c pci.h $(KERNEL_PRIVATE_HEADERS) $(if $(KERNEL_FLAGS),acpi.h) Makefile | $(BUILD)
	$(CC) $(CFLAGS) $(KERNEL_FLAGS) -c $< -o $@

$(BUILD)/random.o: random.c $(KERNEL_PRIVATE_HEADERS) Makefile | $(BUILD)
	$(CC) $(CFLAGS) $(KERNEL_FLAGS) -c $< -o $@

$(BUILD)/siphash.o: $(SHARED)/crypto/siphash.c $(SHARED)/crypto/siphash.h $(SHARED)/base.h Makefile | $(BUILD)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD)/process.o: process.c $(KERNEL_PRIVATE_HEADERS) drivers/block.h boot_image.h ramfs.h Makefile | $(BUILD)
	$(CC) $(CFLAGS) $(TIMING_FLAGS) $(KERNEL_FLAGS) -c $< -o $@

$(BUILD)/scheduler.o: scheduler.c $(KERNEL_PRIVATE_HEADERS) drivers/virtio_net.h port.h Makefile | $(BUILD)
	$(CC) $(CFLAGS) $(TIMING_FLAGS) $(KERNEL_FLAGS) -c $< -o $@

$(BUILD)/thread.o: thread.c $(KERNEL_PRIVATE_HEADERS) Makefile | $(BUILD)
	$(CC) $(CFLAGS) $(KERNEL_FLAGS) $(if $(filter 1,$(KERNEL_NET_WAKE_FIFO)),-DGREENFIELD_NET_WAKE_FIFO) -c $< -o $@

$(BUILD)/query.o: query.c $(KERNEL_PRIVATE_HEADERS) Makefile | $(BUILD)
	$(CC) $(CFLAGS) $(KERNEL_FLAGS) -c $< -o $@

$(BUILD)/acpi.o: acpi.c acpi.h pci.h $(BOOT_HEADER) $(SHARED)/uefi_boot.h $(SHARED)/base.h Makefile | $(BUILD)
	$(CC) $(CFLAGS) $(KERNEL_FLAGS) -c $< -o $@

$(BUILD)/amdvi.o: drivers/amdvi.c drivers/amdvi.h dma.h $(KERNEL_PRIVATE_HEADERS) Makefile | $(BUILD)
	$(CC) $(CFLAGS) $(KERNEL_FLAGS) -c $< -o $@

$(BUILD)/framebuffer.o: framebuffer.c framebuffer.h $(SHARED)/base.h Makefile | $(BUILD)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD)/framebuffer-check: tests/framebuffer-check.c framebuffer.c framebuffer.h $(SHARED)/base.h Makefile | $(BUILD)
	$(CC) -std=c11 -O2 -Wall -Wextra -Werror -Wconversion -Wshadow -I. -I$(SHARED) \
		tests/framebuffer-check.c framebuffer.c -o $@

$(BUILD)/uefi-memory-check: tests/uefi-memory-check.c vm.c acpi.c acpi.h $(KERNEL_PRIVATE_HEADERS) Makefile | $(BUILD)
	$(CC) -std=c11 -O2 -Wall -Wextra -Werror -Wconversion -Wshadow -ffunction-sections \
		-DGREENFIELD_UEFI -I. -I$(SHARED) -Wl,--gc-sections tests/uefi-memory-check.c vm.c acpi.c -o $@

$(BUILD)/pci.o: pci.c pci.h port.h $(KERNEL_PRIVATE_HEADERS) Makefile | $(BUILD)
	$(CC) $(CFLAGS) $(KERNEL_FLAGS) -c $< -o $@

$(BUILD)/pci_caps.o: pci_caps.c pci.h $(SHARED)/base.h Makefile | $(BUILD)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD)/pci_irq.o: pci_irq.c pci_irq.h pci.h $(KERNEL_PRIVATE_HEADERS) Makefile | $(BUILD)
	$(CC) $(CFLAGS) $(KERNEL_FLAGS) -c $< -o $@

$(BUILD)/xhci.o: drivers/xhci.c drivers/xhci.h drivers/rtl815x.h kernel.h net.h pci.h pci_irq.h cpu.h $(BOOT_HEADER) $(SHARED)/base.h Makefile | $(BUILD)
	$(CC) $(CFLAGS) $(TIMING_FLAGS) $(KERNEL_FLAGS) -c $< -o $@

$(addprefix $(BUILD)/,rtl8152.o rtl8153.o rtl815x.o): $(BUILD)/%.o: drivers/%.c drivers/rtl815x.h drivers/xhci.h kernel.h net.h pci.h $(BOOT_HEADER) $(SHARED)/base.h Makefile | $(BUILD)
	$(CC) $(CFLAGS) $(KERNEL_FLAGS) -c $< -o $@

.PHONY: kernel-rtl815x-check
kernel-rtl815x-check: $(BUILD)/rtl815x-check
	$(BUILD)/rtl815x-check

RTL815X_SOURCES := drivers/rtl8152.c drivers/rtl8153.c drivers/rtl815x.c
$(BUILD)/rtl815x-check: tests/rtl815x-check.c $(RTL815X_SOURCES) drivers/rtl815x.h drivers/xhci.h $(KERNEL_PRIVATE_HEADERS) Makefile | $(BUILD)
	$(CC) -std=c11 -O2 -Wall -Wextra -Werror -Wconversion -Wshadow -DUEFI_RTL815X_TEST -I. -I$(SHARED) \
		tests/rtl815x-check.c $(RTL815X_SOURCES) -o $@

$(BUILD)/uefi_platform.o: uefi_platform.c uefi_platform.h $(KERNEL_PRIVATE_HEADERS) pci.h acpi.h drivers/amdvi.h dma.h drivers/rtl8168.h drivers/xhci.h $(SHARED)/rtl8168_info.h Makefile | $(BUILD)
	$(CC) $(CFLAGS) $(TIMING_FLAGS) $(KERNEL_FLAGS) -c $< -o $@

$(BUILD)/virtio_net.o: drivers/virtio_net.c drivers/virtio_net.h drivers/virtio_pci.h pci_irq.h pci.h $(KERNEL_PRIVATE_HEADERS) port.h Makefile | $(BUILD)
	$(CC) $(CFLAGS) $(if $(filter 1,$(KERNEL_NET_TX_FAULT)),-DNET_TX_FAULT_TEST) -c $< -o $@

$(BUILD)/virtio_pci.o: drivers/virtio_pci.c drivers/virtio_pci.h pci_irq.h pci.h $(KERNEL_PRIVATE_HEADERS) Makefile | $(BUILD)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD)/rtl8168.o: drivers/rtl8168.c drivers/rtl8168.h kernel.h net.h cpu.h cpu_offsets.h pci.h pci_irq.h $(SHARED)/rtl8168_info.h $(BOOT_HEADER) $(SHARED)/base.h Makefile $(if $(filter 1,$(KERNEL_UEFI_AMDVI)),drivers/amdvi.h dma.h) | $(BUILD)
	$(CC) $(CFLAGS) $(KERNEL_FLAGS) -c $< -o $@

.PHONY: kernel-rtl8168-check
kernel-rtl8168-check: $(BUILD)/rtl8168-check $(BUILD)/rtl8168-net-check
	$(BUILD)/rtl8168-check
	$(BUILD)/rtl8168-net-check
	@echo 'PASS: RTL8168H diagnostics, bounded DMA exchange, and polled Ethernet'

$(BUILD)/rtl8168-check: tests/rtl8168-check.c drivers/rtl8168.c drivers/rtl8168.h pci_caps.c pci.h $(SHARED)/rtl8168_info.h $(SHARED)/base.h Makefile | $(BUILD)
	$(CC) -std=c11 -O2 -Wall -Wextra -Werror -Wconversion -Wshadow -DUEFI_RTL8168_TEST -I. -I$(SHARED) \
		tests/rtl8168-check.c drivers/rtl8168.c pci_caps.c -o $@

$(BUILD)/rtl8168-net-check: tests/rtl8168-check.c drivers/rtl8168.c drivers/rtl8168.h kernel.h net.h pci.h pci_caps.c $(SHARED)/rtl8168_info.h $(BOOT_HEADER) $(SHARED)/base.h Makefile | $(BUILD)
	$(CC) -std=c11 -O2 -Wall -Wextra -Werror -Wconversion -Wshadow -DUEFI_RTL8168_NET $(if $(filter 1,$(KERNEL_RTL8168_RX_LOAN)),-DUEFI_RTL8168_RX_LOAN) $(if $(filter 1,$(KERNEL_RTL8168_TX_SG)),-DUEFI_RTL8168_TX_SG) -I. -I$(SHARED) \
		tests/rtl8168-check.c drivers/rtl8168.c pci_caps.c -o $@

$(BUILD)/ramfs.o: ramfs.c ramfs.h $(ROOT)/src/shared/base.h $(BOOT_HEADER) Makefile | $(BUILD)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD)/elf.o: elf.c elf.h $(ROOT)/src/shared/base.h Makefile | $(BUILD)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD)/init.user.o: $(ROOT)/src/system/init/init.c $(ROOT)/src/shared/base.h $(BOOT_HEADER) Makefile | $(BUILD)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD)/shell.user.o: $(ROOT)/src/userland/shell/shell.c $(ROOT)/src/userland/commands.h $(ROOT)/src/userland/shell_args.h $(ROOT)/src/shared/base.h $(BOOT_HEADER) boot_image.h programs.inc Makefile | $(BUILD)
	$(CC) $(CFLAGS) $(if $(filter 1,$(KERNEL_GND)),-Oz -DGREENFIELD_GND) $(if $(DOCS_BENCH_DEFINE),$(DOCS_BENCH_DEFINE),$(if $(filter 1,$(KERNEL_UEFI_RTL8168_NET) $(KERNEL_MINECRAFT)),-DBOOT_AUTO_DHCP)) $(if $(KERNEL_SSH_DIR),-DGREENFIELD_SSH) $(MINECRAFT_DEFINE) -c $< -o $@

$(BUILD)/shutdown.user.o: $(ROOT)/src/userland/shutdown/shutdown.c $(ROOT)/src/shared/base.h $(BOOT_HEADER) Makefile | $(BUILD)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD)/probe_start.user.o: tests/probe.S Makefile | $(BUILD)
	$(CC) $(TARGET) $(USER_SIMD) -c $< -o $@

$(BUILD)/netprobe.user.o: tests/netprobe.c $(ROOT)/src/userland/commands.h $(ROOT)/src/shared/base.h $(BOOT_HEADER) Makefile | $(BUILD)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD)/probe.user.o $(BUILD)/memprobe.user.o $(BUILD)/blockprobe.user.o $(BUILD)/queryprobe.user.o $(BUILD)/queryworker.user.o: $(BUILD)/%.user.o: tests/%.c $(SHARED)/base.h $(BOOT_HEADER) Makefile | $(BUILD)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD)/blockprobe.user.o: $(ROOT)/src/userland/commands.h

$(BUILD)/probe.user.o: $(ROOT)/src/userland/commands.h
$(BUILD)/probe.user.o: CFLAGS += $(USER_SIMD)

$(BUILD)/%.user.o: %.c $(ROOT)/src/userland/commands.h $(ROOT)/src/shared/base.h $(BOOT_HEADER) Makefile | $(BUILD)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD)/rtl8168.user.o: $(SHARED)/rtl8168_info.h
$(BUILD)/ps.user.o $(BUILD)/top.user.o: $(ROOT)/src/userland/process_commands.h

$(BUILD)/%.user.elf: $(BUILD)/%.user.o user.ld Makefile
	$(LD) --fatal-warnings --no-undefined -z max-page-size=4096 -T user.ld $< -o $@

$(BUILD)/probe.user.elf: $(BUILD)/probe_start.user.o $(BUILD)/probe.user.o user.ld Makefile
	$(LD) --fatal-warnings --no-undefined -z max-page-size=4096 -T user.ld $(filter %.o,$^) -o $@

$(BUILD)/queryprobe.user.elf: $(BUILD)/queryprobe.user.o $(BUILD)/guest/arch.o user.ld Makefile
	$(LD) --fatal-warnings --no-undefined --gc-sections -z max-page-size=4096 -T user.ld $(filter %.o,$^) -o $@

$(addprefix $(BUILD)/guest/,$(addsuffix .o,$(NET_COMMANDS))): $(BUILD)/guest/%.o: %.c $(ROOT)/src/userland/net_commands.h Makefile
	mkdir -p $(@D)
	$(CC) $(DOCS_FLAGS) -c $< -o $@

$(addprefix $(BUILD)/,$(addsuffix .user.elf,$(NET_COMMANDS))): $(BUILD)/%.user.elf: $(BUILD)/guest/%.o $(NET_COMMON) user.ld Makefile
	$(LD) --fatal-warnings --no-undefined --gc-sections -z max-page-size=4096 \
		-T user.ld $(filter %.o,$^) -o $@

$(DOCS_ASSETS): $(wildcard $(DOCS)/core/* $(DOCS)/client/*) $(ROOT)/Makefile
	$(MAKE) -C $(ROOT) OS=linux ARCH=x86_64 build/x86_64/release/docs_assets.h

$(BUILD)/guest/%.o: $(SHARED)/%.c Makefile
	mkdir -p $(@D)
	$(CC) $(DOCS_FLAGS) -c $< -o $@

$(BUILD)/guest/runtime/%.o: $(GUEST)/%.c Makefile
	mkdir -p $(@D)
	$(CC) $(DOCS_FLAGS) -c $< -o $@

$(BUILD)/guest/runtime/docs_start.o: $(GUEST)/docs_start.c $(DOCS)/server/docs_platform.h Makefile
	mkdir -p $(@D)
	$(CC) $(DOCS_FLAGS) -I$(DOCS)/server -c $< -o $@

$(BUILD)/guest/arch.o: $(SHARED)/arch_x86_64.S Makefile
	mkdir -p $(@D)
	$(CC) $(TARGET) -c $< -o $@

$(BUILD)/guest/aes_x86_64.o: $(SHARED)/crypto/aes_x86_64.S Makefile
	mkdir -p $(@D)
	$(CC) $(TARGET) -c $< -o $@

$(BUILD)/guest/server.o $(BUILD)/guest/websocket.o: $(BUILD)/guest/%.o: $(DOCS)/server/%.c $(DOCS_ASSETS) Makefile
	mkdir -p $(@D)
	$(CC) $(DOCS_FLAGS) -I$(DOCS)/core -I$(dir $(DOCS_ASSETS)) -c $< -o $@

$(BUILD)/guest/doc.o: $(DOCS)/core/doc.c Makefile
	mkdir -p $(@D)
	$(CC) $(DOCS_FLAGS) -c $< -o $@

$(BUILD)/docs.user.elf: $(DOCS_OBJECTS) user.ld Makefile
	$(LD) --fatal-warnings --no-undefined --gc-sections -z max-page-size=4096 \
		-T user.ld $(DOCS_OBJECTS) -o $@

ifneq ($(KERNEL_SSH_DIR),)
SSH := $(ROOT)/src/userland/sshd
SSH_OBJECTS := $(addprefix $(BUILD)/guest/,sshd.o ssh_transport.o ssh_keys.o \
	crypto/aes.o crypto/aes_gcm.o crypto/aes_portable.o crypto/crypto_util.o \
	crypto/curve25519.o crypto/rsa.o crypto/sha256.o crypto/sha512.o) $(NET_COMMON)

$(BUILD)/guest/sshd.o $(BUILD)/guest/ssh_transport.o: $(BUILD)/guest/%.o: $(SSH)/%.c Makefile
	mkdir -p $(@D)
	$(CC) $(DOCS_FLAGS) -c $< -o $@

$(BUILD)/guest/ssh_keys.o: $(SSH)/ssh_keys.S $(KERNEL_SSH_DIR)/host.der $(KERNEL_SSH_DIR)/host.blob $(KERNEL_SSH_DIR)/authorized.blob Makefile
	mkdir -p $(@D)
	$(CC) $(TARGET) -I"$(KERNEL_SSH_DIR)" -c $< -o $@

$(BUILD)/sshd.user.elf: $(SSH_OBJECTS) user.ld Makefile
	$(LD) --fatal-warnings --no-undefined --gc-sections -z max-page-size=4096 -T user.ld $(filter %.o,$^) -o $@

-include $(SSH_OBJECTS:.o=.d)
endif

$(BUILD)/guest/gnd_start.o: gnd_start.c $(BOOT_HEADER) | $(BUILD)
	mkdir -p "$(@D)"
	$(CC) $(DOCS_FLAGS) -c $< -o $@

$(BUILD)/guest/gnd_%.o: DOCS_FLAGS += -DGREENFIELD_GUEST
$(BUILD)/guest/gnd_%.o: $(GND)/%.c $(GND)/service.h Makefile | $(BUILD)
	mkdir -p "$(@D)"
	$(CC) $(DOCS_FLAGS) -I$(BUILD) -c $< -o $@

$(BUILD)/gnd_unicode.h: $(GND)/unicode.mjs | $(BUILD)
	node $< >$@.tmp && mv $@.tmp $@

$(BUILD)/gnd_style.h: $(GND)/style.css | $(BUILD)
	{ printf 'static const u8 gnd_style[] = {\n'; xxd -i <$< && printf '};\n'; } >$@.tmp && mv $@.tmp $@

$(BUILD)/guest/gnd_unicode.o: $(BUILD)/gnd_unicode.h
$(BUILD)/guest/gnd_server.o: $(BUILD)/gnd_style.h

$(BUILD)/gnd.user.elf: $(GND_OBJECTS) user.ld Makefile
	$(LD) --fatal-warnings --no-undefined --gc-sections --strip-all -z max-page-size=4096 -T user.ld $(GND_OBJECTS) -o $@

$(BUILD)/guest/minecraft/%.o: $(MINECRAFT)/%.c Makefile
	mkdir -p $(@D)
	$(CC) $(MINECRAFT_FLAGS) -c $< -o $@

$(BUILD)/minecraft.user.elf: $(MINECRAFT_OBJECTS) $(MINECRAFT_RUNTIME) user.ld Makefile
	$(LD) --fatal-warnings --no-undefined --gc-sections -z max-page-size=4096 -T user.ld $(filter %.o,$^) -o $@

$(addprefix $(BUILD)/guest/,$(addsuffix .o,bench_parallel bench_stream)): $(BUILD)/guest/%.o: $(ROOT)/src/tools/%.c $(ROOT)/src/tools/bench.h $(ROOT)/src/tools/bench_work.h Makefile
	mkdir -p $(@D)
	$(CC) $(DOCS_FLAGS) -DGREENFIELD_GUEST -DRT_PROFILE='"greenfield"' -c $< -o $@

$(BUILD)/guest/smpprobe.o: tests/smpprobe.c Makefile
	mkdir -p $(@D)
	$(CC) $(DOCS_FLAGS) -c $< -o $@

$(BUILD)/guest/bench_start.o: tests/bench_start.c $(BOOT_HEADER) Makefile
	mkdir -p $(@D)
	$(CC) $(DOCS_FLAGS) -c $< -o $@

$(addprefix $(BUILD)/,$(addsuffix .user.elf,$(SMP_PROGRAMS))): $(BUILD)/%.user.elf: $(BUILD)/guest/%.o $(BUILD)/guest/bench_start.o $(SMP_RUNTIME) user.ld Makefile
	$(LD) --fatal-warnings --no-undefined --gc-sections -z max-page-size=4096 -T user.ld $(filter %.o,$^) -o $@

.PHONY: kernel-tcp-host-check kernel-tcp-fuzz kernel-tcp-ipv6-check
TCP_HOST_SOURCES := tests/tcp-host-check.c $(SHARED)/crypto/siphash.c $(GUEST)/tcp_options.c $(GUEST)/net_ipv6.c
TCP_HOST_HEADERS := $(wildcard $(GUEST)/tcp_*.h) $(GUEST)/net_ipv6.h $(GUEST)/tcp_greenfield.c $(BOOT_HEADER) $(SHARED)/base.h $(SHARED)/crypto/siphash.h
$(BUILD)/tcp-host-check: $(TCP_HOST_SOURCES) $(TCP_HOST_HEADERS) Makefile | $(BUILD)
	$(CC) -std=c11 -O1 -g $(TCP_POOL_FLAGS) -fsanitize=address,undefined -I$(SHARED) -I$(GUEST) $(TCP_HOST_SOURCES) -o $@
$(BUILD)/tcp-fuzz: $(TCP_HOST_SOURCES) $(TCP_HOST_HEADERS) Makefile | $(BUILD)
	$(CC) -std=c11 -O1 -g $(TCP_POOL_FLAGS) -DGREENFIELD_TCP_FUZZ -fsanitize=fuzzer,address,undefined \
		-I$(SHARED) -I$(GUEST) $(TCP_HOST_SOURCES) -o $@
kernel-tcp-host-check: $(BUILD)/tcp-host-check
	$(BUILD)/tcp-host-check
kernel-tcp-ipv6-check: $(IMAGE)
	node tests/tcp-ipv6-check.mjs "$(KERNEL_TIMEOUT)" "$(QEMU)" $(QEMU_ARGS) $(QEMU_STDIO)
KERNEL_TCP_FUZZ_TIME ?= 15
KERNEL_TCP_FUZZ_RUNS ?= 100000000
KERNEL_TCP_FUZZ_SEED ?= 0
kernel-tcp-fuzz: $(BUILD)/tcp-fuzz
	$(BUILD)/tcp-fuzz -runs=$(KERNEL_TCP_FUZZ_RUNS) -max_total_time=$(KERNEL_TCP_FUZZ_TIME) \
		-seed=$(KERNEL_TCP_FUZZ_SEED) -max_len=1514

.PHONY: kernel-smp-check
.PHONY: kernel-block-check
ifneq ($(KERNEL_BLOCK_TEST),0)
kernel-block-check: $(IMAGE)
	$(if $(filter uefi,$(KERNEL_BOOT)),KERNEL_BLOCK_EFI_DIR="$(EFI_DIR)" KERNEL_BLOCK_ESP="$(BUILD)/esp") \
		KERNEL_BLOCK_AMDVI=$(KERNEL_UEFI_AMDVI) KERNEL_BLOCK_BUSY_POLL=$(KERNEL_BLOCK_BUSY_POLL) \
		node tests/block-check.mjs "$(KERNEL_TIMEOUT)" "$(KERNEL_BLOCK_TEST)" "$(QEMU)" $(QEMU_ARGS) $(QEMU_STDIO)
else
kernel-block-check:
	$(MAKE) KERNEL_BLOCK_TEST=1 kernel-block-check
endif

ifeq ($(KERNEL_SMP_TEST),1)
kernel-smp-check: $(IMAGE)
	KERNEL_VM_BKL=$(KERNEL_VM_BKL) node tests/smp-check.mjs "$(KERNEL_TIMEOUT)" "$(QEMU)" $(QEMU_ARGS) $(QEMU_STDIO)
else
kernel-smp-check:
	$(MAKE) KERNEL_SMP_TEST=1 kernel-smp-check
endif

-include $(DOCS_OBJECTS:.o=.d) $(GND_OBJECTS:.o=.d) $(NET_COMMON:.o=.d) $(addprefix $(BUILD)/guest/,$(addsuffix .d,$(NET_COMMANDS)))
-include $(MINECRAFT_OBJECTS:.o=.d)
-include $(SMP_RUNTIME:.o=.d) $(addprefix $(BUILD)/guest/,$(addsuffix .d,$(SMP_PROGRAMS)))

$(BUILD)/images.o: images.S boot_image.h programs.inc $(USER_ELFS) Makefile | $(BUILD)
	$(CC) $(TARGET) $(KERNEL_FLAGS) -I$(BUILD) -c $< -o $@

$(ELF): $(OBJECTS) kernel.ld Makefile
	$(LD) --fatal-warnings --no-undefined $(KERNEL_LINK) -T kernel.ld $(OBJECTS) -o $@

ifeq ($(KERNEL_BOOT),uefi)
$(IMAGE): $(ELF) $(wildcard $(ROOT)/src/system/uefi/*) $(SHARED)/uefi_boot.h framebuffer.c framebuffer.h
	$(MAKE) -C $(ROOT)/src/system/uefi BUILD="$(abspath $(BUILD))"
else
$(IMAGE): $(ELF)
	$(OBJCOPY) -O binary $< $@
endif
