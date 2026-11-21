CC := clang
EFI_LD := lld-link

ROOT := ../../..
BUILD ?= $(ROOT)/build/kernel/x86_64/uefi
BUILD := $(abspath $(BUILD))
EFI := $(BUILD)/esp/EFI/BOOT/BOOTX64.EFI
CFLAGS := --target=x86_64-pc-windows-msvc -std=c11 -O2 -ffreestanding -fno-builtin \
	-fno-stack-protector -mno-red-zone -mgeneral-regs-only -Wall -Wextra -Werror \
	-Wconversion -Wshadow -Wstrict-prototypes -I$(ROOT)/src/shared

include $(ROOT)/src/tools/conformance/scan.mk

.PHONY: conformance-source
conformance-source:
	$(call conformance_scan,$(abspath $(wildcard *.c *.S)) $(abspath $(ROOT)/src/projects/kernel/framebuffer.c),$(CFLAGS))

.DEFAULT_GOAL := loader
.DELETE_ON_ERROR:
.PHONY: loader
loader: $(EFI)

$(BUILD)/loader.obj: loader.c $(ROOT)/src/projects/kernel/framebuffer.h $(ROOT)/src/shared/uefi_boot.h $(ROOT)/src/shared/base.h Makefile
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD)/payload.obj: payload.S $(BUILD)/kernel-uefi.elf Makefile
	$(CC) --target=x86_64-pc-windows-msvc -I$(BUILD) -c $< -o $@

$(BUILD)/console.obj: $(ROOT)/src/projects/kernel/framebuffer.c $(ROOT)/src/projects/kernel/framebuffer.h $(ROOT)/src/shared/base.h Makefile
	$(CC) $(CFLAGS) -c $< -o $@

$(EFI): $(BUILD)/loader.obj $(BUILD)/payload.obj $(BUILD)/console.obj Makefile
	mkdir -p $(@D)
	$(EFI_LD) /subsystem:efi_application /entry:efi_main /nodefaultlib /out:$@ $(filter %.obj,$^)
