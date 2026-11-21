include src/tools/conformance/scan.mk

.PHONY: conformance-check policy-check conformance-binaries conformance-runtime conformance-source-native \
	conformance-source-wasm conformance-elf

ifeq ($(LTO),0)
CONFORMANCE ?= $(BUILD)/conformance

$(BUILD)/conformance.o: src/tools/conformance/conformance.c $(HEADERS) Makefile | $(BUILD)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD)/conformance: $(BUILD)/conformance.o $(SHARED) $(BUILD)/io_$(OS).o $(LINKER)
	$(DOCS_LINK)

CONFORMANCE_GUEST_SHARED := $(wildcard src/shared/*_greenfield.c)
CONFORMANCE_OS_SHARED := $(wildcard src/shared/os_*.c src/shared/io_*.c src/shared/*_macos.c)
CONFORMANCE_RUNTIME_INPUTS := $(filter-out $(CONFORMANCE_GUEST_SHARED) $(CONFORMANCE_OS_SHARED),$(wildcard src/shared/*.c)) \
	$(wildcard src/shared/crypto/*.c src/shared/tls/*.c) src/shared/os_$(OS).c src/shared/io_$(OS).c
CONFORMANCE_TOOLS := $(filter-out src/tools/bench_hosted.c src/tools/rtinspect.c,$(wildcard src/tools/*.c)) \
	$(wildcard src/tools/conformance/*.c)
CONFORMANCE_APPS := $(wildcard $(DOCS_SERVER_DIR)/*.c $(DOCS_TESTS)/*.c $(DOCS_CORE)/*.c) \
	$(filter-out $(GND_DIR)/ap_worker.c,$(wildcard $(GND_DIR)/*.c)) $(wildcard src/projects/emu/*.c)

conformance-source-native: $(DOCS_ASSETS) $(BUILD)/gnd_unicode.h $(BUILD)/gnd_style.h
	$(call conformance_scan,$(CONFORMANCE_RUNTIME_INPUTS) $(CONFORMANCE_TOOLS) $(CONFORMANCE_APPS),$(CFLAGS) -DGND_CONFORMANCE -I$(BUILD) -I$(DOCS_CORE))
	$(call conformance_scan,$(ARCH_SOURCE),--target=$(TARGET))
ifeq ($(OS)-$(ARCH),linux-x86_64)
	$(call conformance_scan,$(wildcard src/projects/emu/tests/*.S),--target=x86_64-unknown-none-elf -DEMU_DIFFERENTIAL -DEMU_BENCH -DEMU_BENCH_PAGES)
endif
ifeq ($(OS),macos)
	$(call conformance_scan,$(wildcard src/linker/*.c) src/tools/rtinspect.c $(filter-out src/shared/os_macos.c src/shared/io_macos.c,$(wildcard src/shared/*_macos.c)),$(CFLAGS) -DRT_DIAGNOSTICS -DRT_PGO_GENERATE)
	$(call conformance_scan,$(wildcard src/linker/*.S),--target=$(TARGET))
endif

conformance-source-wasm:
	$(call conformance_scan,$(DOCS_CORE)/doc.c $(DOCS_CLIENT)/doc_wasm.c $(DOCS_TESTS)/check_core.c,$(filter-out -Wl% -nostdlib,$(DOCS_WASM_FLAGS)))

policy-check: $(CONFORMANCE)
	"$(CONFORMANCE)" self-test
	$(MAKE) conformance-source-native conformance-source-wasm CONFORMANCE="$(abspath $(CONFORMANCE))"
ifeq ($(OS),macos)
	$(MAKE) conformance-source-native OS=linux ARCH=aarch64 CONFORMANCE="$(abspath $(CONFORMANCE))"
	$(MAKE) conformance-source-native OS=linux ARCH=x86_64 CONFORMANCE="$(abspath $(CONFORMANCE))"
else
	$(MAKE) conformance-source-native OS=linux ARCH=$(if $(filter aarch64,$(ARCH)),x86_64,aarch64) CONFORMANCE="$(abspath $(CONFORMANCE))"
endif
	$(MAKE) -C src/projects/kernel conformance-source KERNEL_BOOT=multiboot KERNEL_GND=1 CONFORMANCE="$(abspath $(CONFORMANCE))"
	$(MAKE) -C src/projects/kernel conformance-source KERNEL_BOOT=uefi CONFORMANCE="$(abspath $(CONFORMANCE))"
	$(MAKE) -C src/system/uefi conformance-source CONFORMANCE="$(abspath $(CONFORMANCE))"
	@printf '%s\n' 'PASS: source policy'

conformance-binaries: $(CONFORMANCE) docs gnd-import gnd-server
	$(DOCS_AUDIT) "$(CONFORMANCE)"
	$(MAKE) conformance-elf OS=linux ARCH=x86_64 CONFORMANCE="$(abspath $(CONFORMANCE))"

ifeq ($(OS)-$(ARCH),linux-x86_64)
conformance-elf: docs gnd-import gnd-server
	$(MAKE) -C src/projects/kernel conformance-symbols NM="$(NM)" CONFORMANCE="$(abspath $(CONFORMANCE))"
	@set -eu; tmp=$$(mktemp); trap 'rm -f "$$tmp"' EXIT HUP INT TERM; \
	for spec in docs:docs_server gnd-server:gnd-server gnd-import:gnd-import; do \
		"$(NM)" --defined-only --format=just-symbols "$(BUILD)/$${spec#*:}" >"$$tmp"; \
		"$(CONFORMANCE)" symbols "$$tmp" "$${spec%%:*}"; \
	done
	@printf '%s\n' 'PASS: required and forbidden ELF symbols'
endif

$(BUILD)/conformance_faults.o: src/tools/conformance/faults.c $(HEADERS) Makefile | $(BUILD)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD)/conformance_os.o: src/shared/os_$(OS).c $(HEADERS) Makefile | $(BUILD)
	$(CC) $(CFLAGS) -Dvm_reserve=conformance_real_vm_reserve -Dvm_commit=conformance_real_vm_commit \
		-Dvm_release=conformance_real_vm_release -Dthread_start=conformance_real_thread_start -c $< -o $@

$(BUILD)/conformance_faults: $(BUILD)/conformance_faults.o $(BUILD)/conformance_os.o $(filter-out $(BUILD)/os_$(OS).o,$(SHARED)) $(LINKER)
	$(DOCS_LINK)

$(BUILD)/gnd_server_conformance.o: $(GND_DIR)/server.c $(BUILD)/gnd_style.h $(HEADERS) Makefile | $(BUILD)
	$(CC) $(CFLAGS) -DGND_CONFORMANCE -I$(BUILD) -c $< -o $@

$(BUILD)/gnd-conformance: $(BUILD)/gnd_server_conformance.o $(filter-out $(BUILD)/gnd_server.o,$(GND_SERVER_OBJECTS)) $(SHARED) $(LINKER)
	$(DOCS_LINK)

TIMEOUT ?= timeout
conformance-runtime: check docs-check docs-smoke gnd-import gnd-server $(BUILD)/conformance_faults $(BUILD)/gnd-conformance
	WORKERS=4 "$(TIMEOUT)" 15 "$(BUILD)/conformance_faults"
	node $(GND_DIR)/check.mjs "$(abspath $(BUILD)/gnd-import)" "$(abspath $(BUILD)/gnd-server)" \
		--conformance "$(abspath $(BUILD)/gnd-conformance)"

conformance-check: policy-check
	$(MAKE) conformance-binaries conformance-runtime
else
conformance-check policy-check conformance-binaries conformance-runtime:
	@echo '$@ requires LTO=0 (the ELF checks need symbols).' >&2; exit 2
endif
