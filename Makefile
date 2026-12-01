CC := clang
LD := ld.lld
NM := llvm-nm
READELF := llvm-readelf
PROFILE ?= release
LTO ?= 0
PGO ?= off
DIAGNOSTICS ?= 0
OPTIMIZE ?= O2
ifeq ($(filter $(OPTIMIZE),O2 Os Oz),)
$(error OPTIMIZE must be O2, Os or Oz)
endif
ifneq ($(OPTIMIZE),O2)
ifneq ($(LTO),1)
$(error OPTIMIZE=Os/Oz requires LTO=1)
endif
ifneq ($(PROFILE),release)
$(error OPTIMIZE=Os/Oz currently requires PROFILE=release)
endif
ifneq ($(PGO),off)
$(error OPTIMIZE=Os/Oz is separate from the current O2 PGO corpus)
endif
endif
OPT_PATH := $(if $(filter O2,$(OPTIMIZE)),,$(OPTIMIZE)/)
ifneq ($(DIAGNOSTICS),0)
ifneq ($(DIAGNOSTICS),1)
$(error DIAGNOSTICS must be 0 or 1)
endif
ifneq ($(PGO),off)
$(error DIAGNOSTICS=1 cannot be combined with PGO)
endif
endif
PGO_DIR ?= build/macos/aarch64/pgo-profiles
ifneq ($(PGO),off)
ifeq ($(filter $(PGO),generate use),)
$(error PGO must be off, generate or use)
endif
ifneq ($(LTO),1)
$(error PGO currently requires LTO=1)
endif
ifneq ($(PROFILE),release)
$(error PGO currently requires PROFILE=release)
endif
endif
OS ?= $(if $(filter Darwin,$(shell uname -s)),macos,linux)
ARCH ?= $(if $(filter arm64 aarch64,$(shell uname -m)),aarch64,x86_64)
ifeq ($(DIAGNOSTICS),1)
ifneq ($(OS)-$(ARCH),macos-aarch64)
$(error DIAGNOSTICS=1 currently requires macOS AArch64)
endif
endif
ifneq ($(LTO),0)
ifneq ($(LTO),1)
$(error LTO must be 0 or 1)
endif
ifneq ($(OS),macos)
$(error LTO=1 currently requires OS=macos)
endif
endif
BUILD := $(if $(filter macos,$(OS)),build/macos/$(ARCH)/$(if $(filter 1,$(LTO)),lto/)$(OPT_PATH)$(if $(filter-out off,$(PGO)),pgo-$(PGO)/)$(if $(filter 1,$(DIAGNOSTICS)),diagnostics/)$(PROFILE),build/$(ARCH)/$(PROFILE))
TOOLS := runtime_check bench_memory bench_parallel bench_stream bench_primitives
ifeq ($(DIAGNOSTICS),1)
TOOLS += diagnostics_fixture
endif
BINARIES := $(addprefix $(BUILD)/,$(TOOLS))
SHARED_NAMES := base memory os_$(OS) threading
ifeq ($(DIAGNOSTICS),1)
SHARED_NAMES += diagnostics_macos
endif
SHARED := $(addprefix $(BUILD)/,$(addsuffix .o,$(SHARED_NAMES))) $(BUILD)/arch.o
HEADERS := $(wildcard src/shared/*.h) src/tools/bench.h src/tools/bench_work.h
SCENARIO := $(BUILD)/bench_scenarios

ifeq ($(ARCH),x86_64)
TARGET := x86_64-unknown-linux-gnu
ARCH_FLAGS := -march=x86-64-v2 -fcf-protection=branch
else ifeq ($(ARCH),aarch64)
TARGET := aarch64-unknown-linux-gnu
ARCH_FLAGS := -march=armv8.1-a -mno-outline-atomics -ffixed-x18 -mbranch-protection=standard
else
$(error ARCH must be x86_64 or aarch64)
endif

ifeq ($(OS),macos)
ifneq ($(ARCH),aarch64)
$(error macOS currently supports ARCH=aarch64 only)
endif
TARGET := arm64-apple-macos14
ARCH_SOURCE := src/shared/arch_macos.S
LINKER_BUILD := build/macos/aarch64/$(if $(filter 1,$(LTO)),lto/)$(OPT_PATH)linker
LINKER := $(LINKER_BUILD)/linker
LINKER_OBJECTS := $(addprefix $(LINKER_BUILD)/,linker.o sha256.o base.o memory.o os_macos.o arch.o)
LINKER_CHECK_OBJECTS := $(filter-out $(LINKER_BUILD)/linker.o,$(LINKER_OBJECTS))
SEED_OBJECTS := $(patsubst $(LINKER_BUILD)/%,$(LINKER_BUILD)/seed-obj/%,$(LINKER_OBJECTS))
else ifeq ($(OS),linux)
ARCH_SOURCE := src/shared/arch_$(if $(filter x86_64,$(ARCH)),linux_)$(ARCH).S
ARCH_DEPS := $(if $(filter x86_64,$(ARCH)),src/shared/arch_x86_64.S)
else
$(error OS must be macos or linux)
endif

ifeq ($(PROFILE),release)
OPT := -$(OPTIMIZE)
else ifeq ($(PROFILE),debug)
OPT := -O0 -g -DRT_DEBUG
else ifeq ($(PROFILE),stress)
OPT := -O2 -g -DRT_STRESS
else
$(error PROFILE must be release, debug or stress)
endif

CFLAGS := --target=$(TARGET) $(ARCH_FLAGS) $(OPT) -std=c11 -ffreestanding \
	-fno-builtin -fPIE -fvisibility=hidden -fno-common -ffunction-sections \
	-fdata-sections -fno-unwind-tables -fno-asynchronous-unwind-tables \
	-fstack-protector-strong -mstack-protector-guard=global \
	-Wall -Wextra -Werror -Wconversion -Wshadow -Wstrict-prototypes \
	-Wvla -Wframe-larger-than=32768 -MMD -MP -Isrc/shared
ifeq ($(PGO),generate)
CFLAGS += -DRT_PGO_GENERATE
PGO_COLLECTOR := $(BUILD)/profile_macos.o
endif
ifneq ($(PGO),off)
PGO_ROOTS := $(BUILD)/profile_macos.o
endif
ifeq ($(DIAGNOSTICS),1)
CFLAGS += -DRT_DIAGNOSTICS
endif
BUILD_PROFILE := $(PROFILE)$(if $(filter 1,$(LTO)),-lto)$(if $(filter O2,$(OPTIMIZE)),,-$(OPTIMIZE))$(if $(filter-out off,$(PGO)),-pgo-$(PGO))$(if $(filter 1,$(DIAGNOSTICS)),-diagnostics)
LDFLAGS := -pie --no-dynamic-linker -Bsymbolic -z noexecstack -z relro -z now \
	--gc-sections --build-id=none --no-undefined --fatal-warnings -e _start

.PHONY: all cross audit check stress smoke clean bootstrap-linker linker-check hosted-bench pgo-train pgo-profile-check pgo-force diagnostic-tools diagnostics diagnostics-check experiments experiments-check
.SECONDARY: $(SHARED) $(PGO_ROOTS) $(addprefix $(BUILD)/tool_,$(addsuffix .o,$(TOOLS)))
.SECONDARY: $(BUILD)/tool_bench_scenarios.o $(BUILD)/tool_bench_scenarios.bc $(BUILD)/tool_bench_scenarios.lto.o
.DELETE_ON_ERROR:
all: $(BINARIES)

$(BUILD):
	mkdir -p $@

$(BUILD)/%.o: src/shared/%.c $(HEADERS) | $(BUILD)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD)/arch.o: $(ARCH_SOURCE) $(ARCH_DEPS) | $(BUILD)
	$(CC) --target=$(TARGET) -c $< -o $@

$(BUILD)/tool_%.o: src/tools/%.c $(HEADERS) | $(BUILD)
	$(CC) $(CFLAGS) -DRT_PROFILE='"$(BUILD_PROFILE)"' -c $< -o $@

SCENARIO_FLAGS := $(filter-out -MMD -MP,$(CFLAGS)) $(if $(filter 1,$(LTO)),-flto=full)
$(BUILD)/tool_bench_scenarios.o $(BUILD)/tool_bench_scenarios.bc: CFLAGS += -DRT_BENCH_FLAGS='"$(SCENARIO_FLAGS)"'
$(BUILD)/tool_bench_scenarios.o: Makefile
ifeq ($(PGO),off)
experiments: $(SCENARIO)
ifeq ($(OS),macos)
	sh src/tools/audit_macos.sh $(SCENARIO)
else
	NM="$(NM)" READELF="$(READELF)" sh src/tools/audit.sh $(SCENARIO)
endif
experiments-check: experiments
	sh src/tools/scenarios_check.sh "$(SCENARIO)"
else
experiments experiments-check:
	@echo 'Scenario experiments are separate from the current per-program PGO corpus; use PGO=off.' >&2; exit 2
endif

ifeq ($(OS),macos)
LLVM_LINK ?= $(if $(findstring /,$(CC)),$(dir $(CC)))llvm-link
LLVM_OPT ?= $(if $(findstring /,$(CC)),$(dir $(CC)))opt
LLVM_NM ?= $(if $(findstring /,$(CC)),$(dir $(CC)))llvm-nm
LTO_ENV = CC="$(CC)" LLVM_LINK="$(LLVM_LINK)" LLVM_OPT="$(LLVM_OPT)" LLVM_NM="$(LLVM_NM)" \
	LTO_CFLAGS="$(filter-out -MMD -MP -I% -D%,$(CFLAGS))"
ifeq ($(LTO),1)
SHARED_BC := $(addprefix $(BUILD)/,$(addsuffix .bc,$(SHARED_NAMES)))
TOOL_BC := $(addprefix $(BUILD)/tool_,$(addsuffix .bc,$(TOOLS)))
LTO_OBJECTS := $(addprefix $(BUILD)/tool_,$(addsuffix .lto.o,$(TOOLS)))
LINKER_BC := $(patsubst %.o,%.bc,$(filter-out $(LINKER_BUILD)/arch.o,$(LINKER_OBJECTS)))
LINKER_OBJECTS := $(LINKER_BUILD)/lto.o $(LINKER_BUILD)/arch.o
.SECONDARY: $(SHARED_BC) $(TOOL_BC) $(LTO_OBJECTS) $(LINKER_BC)

$(BUILD)/%.bc: src/shared/%.c $(HEADERS) Makefile | $(BUILD)
	$(CC) $(CFLAGS) -flto=full -MF $@.d -c $< -o $@

$(BUILD)/tool_%.bc: src/tools/%.c $(HEADERS) Makefile | $(BUILD)
	$(CC) $(CFLAGS) -flto=full -MF $@.d -DRT_PROFILE='"$(BUILD_PROFILE)"' -c $< -o $@

$(BUILD)/tool_%.lto.o: $(BUILD)/tool_%.bc $(SHARED_BC) src/linker/lto.sh Makefile $(if $(filter use,$(PGO)),$(PGO_DIR)/%.profdata) $(BUILD)/arch.o $(PGO_ROOTS)
	$(LTO_ENV) LTO_NATIVE_OBJECTS="$(BUILD)/arch.o $(PGO_ROOTS)" PGO="$(PGO)" PGO_PROFILE="$(PGO_DIR)/$*.profdata" \
		sh src/linker/lto.sh $@ $(if $(filter debug,$(PROFILE)),O0,$(OPTIMIZE)) $(filter %.bc,$^)
ifeq ($(PGO),use)
	@printf '%s\n' "$(PGO_SELECTION)" > $@.pgo-selection
endif

$(BUILD)/%: $(BUILD)/tool_%.lto.o $(BUILD)/arch.o $(PGO_COLLECTOR) $(LINKER)
	$(LINKER) -o $@ $(filter %.o,$^)

ifeq ($(PGO),use)
PGO_SELECTION := $(shell { printf '%s\n' "$(abspath $(PGO_DIR))"; \
	shasum -a 256 $(addprefix $(PGO_DIR)/,$(addsuffix .profdata,$(TOOLS))); } | shasum -a 256 | cut -d ' ' -f 1)
# Record successful selections per object; Darwin make has whole-second timestamps.
$(foreach object,$(LTO_OBJECTS),$(if $(filter $(PGO_SELECTION),$(shell cat $(object).pgo-selection 2>/dev/null)),,$(eval $(object): pgo-force)))
$(LTO_OBJECTS): | pgo-profile-check
pgo-profile-check:
	@test -f "$(PGO_DIR)/complete" || { echo 'PGO: incomplete training directory; run pgo-train first.' >&2; exit 1; }
	shasum -a 256 -c "$(PGO_DIR)/source-sha256.txt"
endif

$(LINKER_BUILD)/linker.bc: src/linker/linker.c src/linker/sha256.h $(HEADERS) Makefile | $(LINKER_BUILD)
	$(CC) $(LINKER_CFLAGS) -flto=full -MF $@.d -c $< -o $@

$(LINKER_BUILD)/sha256.bc: src/linker/sha256.c src/linker/sha256.h $(HEADERS) Makefile | $(LINKER_BUILD)
	$(CC) $(LINKER_CFLAGS) -flto=full -MF $@.d -c $< -o $@

$(LINKER_BUILD)/%.bc: src/shared/%.c $(HEADERS) Makefile | $(LINKER_BUILD)
	$(CC) $(LINKER_CFLAGS) -flto=full -MF $@.d -c $< -o $@

$(LINKER_BUILD)/lto.o: $(LINKER_BC) src/linker/lto.sh Makefile $(LINKER_BUILD)/arch.o
	$(LTO_ENV) LTO_NATIVE_OBJECTS="$(LINKER_BUILD)/arch.o" PGO=off sh src/linker/lto.sh $@ $(OPTIMIZE) $(filter %.bc,$^)
else
$(BUILD)/%: $(BUILD)/tool_%.o $(SHARED) $(LINKER)
	$(LINKER) -o $@ $(filter %.o,$^)
endif

LINKER_CFLAGS = $(filter-out -O0 -O2 -Os -Oz -g -DRT_DEBUG -DRT_STRESS -DRT_PGO_GENERATE -DRT_DIAGNOSTICS,$(CFLAGS)) -$(OPTIMIZE)
$(LINKER_BUILD):
	mkdir -p $@

$(LINKER_BUILD)/linker.o: src/linker/linker.c src/linker/sha256.h $(HEADERS) | $(LINKER_BUILD)
	$(CC) $(LINKER_CFLAGS) -c $< -o $@

$(LINKER_BUILD)/sha256.o: src/linker/sha256.c src/linker/sha256.h $(HEADERS) | $(LINKER_BUILD)
	$(CC) $(LINKER_CFLAGS) -c $< -o $@

$(LINKER_BUILD)/%.o: src/shared/%.c $(HEADERS) | $(LINKER_BUILD)
	$(CC) $(LINKER_CFLAGS) -c $< -o $@

$(LINKER_BUILD)/arch.o: src/shared/arch_macos.S | $(LINKER_BUILD)
	$(CC) --target=$(TARGET) -c $< -o $@

$(LINKER_BUILD)/seed-obj:
	mkdir -p $@

$(LINKER_BUILD)/seed-obj/linker.o: src/linker/linker.c src/linker/sha256.h $(HEADERS) | $(LINKER_BUILD)/seed-obj
	$(CC) $(LINKER_CFLAGS) -fno-stack-protector -c $< -o $@

$(LINKER_BUILD)/seed-obj/sha256.o: src/linker/sha256.c src/linker/sha256.h $(HEADERS) | $(LINKER_BUILD)/seed-obj
	$(CC) $(LINKER_CFLAGS) -fno-stack-protector -c $< -o $@

$(LINKER_BUILD)/seed-obj/%.o: src/shared/%.c $(HEADERS) | $(LINKER_BUILD)/seed-obj
	$(CC) $(LINKER_CFLAGS) -fno-stack-protector -c $< -o $@

$(LINKER_BUILD)/seed-obj/arch.o: src/shared/arch_macos.S | $(LINKER_BUILD)/seed-obj
	$(CC) --target=$(TARGET) -c $< -o $@

# The retained seed breaks the bootstrap cycle; normal rebuilds use project code.
ifeq ($(LTO),1)
$(LINKER_BUILD)/linker.seed: | $(LINKER_BUILD)
	$(MAKE) LTO=0 OPTIMIZE=O2 LINKER_BUILD=build/macos/aarch64/linker bootstrap-linker
	cp build/macos/aarch64/linker/linker $@
else
$(LINKER_BUILD)/linker.seed: | $(SEED_OBJECTS)
	@test -n "$(BOOTSTRAP_LINKER)" || { \
		echo 'First build: make bootstrap-linker BOOTSTRAP_LINKER=/path/to/newos/linker' >&2; exit 1; }
	"$(BOOTSTRAP_LINKER)" --target=mach-o-arm64 --macho-compact -o $@ $(SEED_OBJECTS)
endif

$(LINKER): $(LINKER_OBJECTS) | $(LINKER_BUILD)/linker.seed
	$(LINKER_BUILD)/linker.seed -o $@.stage1 $(LINKER_OBJECTS)
	$@.stage1 -o $@ $(LINKER_OBJECTS)
	rm -f $@.stage1

bootstrap-linker: $(LINKER)

REPORT_BUILD := build/macos/aarch64/$(OPT_PATH)diagnostic-tools
$(REPORT_BUILD):
	mkdir -p $@

$(REPORT_BUILD)/rtinspect.o: src/tools/rtinspect.c src/shared/diagnostics_format.h $(HEADERS) Makefile | $(REPORT_BUILD)
	$(CC) $(LINKER_CFLAGS) -c $< -o $@

$(REPORT_BUILD)/rtinspect: $(REPORT_BUILD)/rtinspect.o $(LINKER_CHECK_OBJECTS) $(LINKER)
	$(LINKER) -o $@ $(filter %.o,$^)

diagnostic-tools: $(REPORT_BUILD)/rtinspect
	sh src/tools/audit_macos.sh $(REPORT_BUILD)/rtinspect

diagnostics: diagnostic-tools
	$(MAKE) DIAGNOSTICS=1 all audit

diagnostics-check: diagnostics
	sh src/tools/diagnostics_check.sh "$(if $(filter 1,$(DIAGNOSTICS)),$(BUILD),$(subst /$(PROFILE),/diagnostics/$(PROFILE),$(BUILD)))" "$(REPORT_BUILD)/rtinspect"
endif

ifeq ($(LTO),0)
ifeq ($(OS),macos)
DOCS_LINK = $(LINKER) -o $@ $(filter %.o,$^)
DOCS_AUDIT = sh src/tools/audit_macos.sh
else
DOCS_LINK = $(LD) $(LDFLAGS) -o $@ $(filter %.o,$^)
DOCS_AUDIT = NM="$(NM)" READELF="$(READELF)" sh src/tools/audit.sh
endif

GND_DIR := src/projects/gnd
GND_SOURCES := import gzip rdf snapshot unicode
GND_OBJECTS := $(addprefix $(BUILD)/gnd_,$(addsuffix .o,$(GND_SOURCES)))
GND_SERVER_OBJECTS := $(addprefix $(BUILD)/gnd_,$(addsuffix .o,server reader pages unicode)) $(BUILD)/io_$(OS).o

$(BUILD)/gnd_%.o: $(GND_DIR)/%.c $(GND_DIR)/convert.h $(GND_DIR)/service.h $(GND_DIR)/format.h $(HEADERS) Makefile | $(BUILD)
	$(CC) $(CFLAGS) -I$(BUILD) -c $< -o $@

$(BUILD)/gnd_unicode.h: $(GND_DIR)/unicode.mjs | $(BUILD)
	node $< >$@.tmp && mv $@.tmp $@

$(BUILD)/gnd_unicode.o: $(BUILD)/gnd_unicode.h

$(BUILD)/gnd_style.h: $(GND_DIR)/style.css | $(BUILD)
	{ printf 'static const u8 gnd_style[] = {\n'; xxd -i <$< && printf '};\n'; } >$@.tmp && mv $@.tmp $@

$(BUILD)/gnd_server.o: $(BUILD)/gnd_style.h

$(BUILD)/gnd-import: $(GND_OBJECTS) $(SHARED) $(LINKER)
	$(DOCS_LINK)

$(BUILD)/gnd-server: $(GND_SERVER_OBJECTS) $(SHARED) $(LINKER)
	$(DOCS_LINK)

.PHONY: gnd-import gnd-server gnd-install-importer gnd-install-server
gnd-import: $(BUILD)/gnd-import
	$(DOCS_AUDIT) $(BUILD)/gnd-import

gnd-server: $(BUILD)/gnd-server
	$(DOCS_AUDIT) $(BUILD)/gnd-server

gnd-install-importer: gnd-import
	@test -n "$(GND_INSTALL)"
	mkdir -p "$(dir $(GND_INSTALL))"
	cp "$(BUILD)/gnd-import" "$(GND_INSTALL).tmp" && mv "$(GND_INSTALL).tmp" "$(GND_INSTALL)"

gnd-install-server: gnd-server
	@test -n "$(GND_INSTALL)"
	mkdir -p "$(dir $(GND_INSTALL))"
	cp "$(BUILD)/gnd-server" "$(GND_INSTALL).tmp" && mv "$(GND_INSTALL).tmp" "$(GND_INSTALL)"

DOCS_SMOKE := $(BUILD)/docs_smoke
DOCS_OBJECTS := $(BUILD)/docs_test_smoke.o $(BUILD)/io_$(OS).o
DOCS_SERVER := $(BUILD)/docs_server
DOCS_CORE_OBJECT := $(BUILD)/docs_core_doc.o
DOCS_CRYPTO := aes aes_gcm aes_portable crypto_util curve25519 hkdf_sha256 hmac_sha2 rsa sha256 sha512
DOCS_TLS := tls13 tls13_record tls13_transcript tls13_server
DOCS_CRYPTO_OBJECTS := $(addprefix $(BUILD)/docs_crypto_,$(addsuffix .o,$(DOCS_CRYPTO)))
DOCS_TLS_OBJECTS := $(addprefix $(BUILD)/docs_tls_,$(addsuffix .o,$(DOCS_TLS)))
DOCS_SERVER_OBJECTS := $(addprefix $(BUILD)/,docs_server_server.o docs_server_platform_hosted.o docs_server_websocket.o io_$(OS).o) \
	$(DOCS_CORE_OBJECT) $(DOCS_CRYPTO_OBJECTS) $(DOCS_TLS_OBJECTS)
DOCS_WASM := $(BUILD)/edit.wasm
DOCS_ASSETS := $(BUILD)/docs_assets.h
DOCS_TEST := $(BUILD)/docs_core_check
DOCS_TEST_OBJECT := $(BUILD)/docs_test_check_core.o
DOCS_TEST_WASM := $(BUILD)/docs_core_check.wasm
DOCS_TLS_TEST := $(BUILD)/docs_tls_core_check
DOCS_TLS_TEST_OBJECT := $(BUILD)/docs_test_check_tls_core.o
DOCS_DIR := src/projects/docs
DOCS_CLIENT := $(DOCS_DIR)/client
DOCS_SERVER_DIR := $(DOCS_DIR)/server
DOCS_CORE := $(DOCS_DIR)/core
DOCS_TESTS := $(DOCS_DIR)/tests
DOCS_EXPORTS := edit_input edit_text edit_ids edit_max edit_clock edit_render edit_apply edit_position
DOCS_WASM_FLAGS := --target=wasm32-unknown-unknown -std=c11 -O2 -ffreestanding -fno-builtin -nostdlib \
	-Wall -Wextra -Werror -Wconversion -Wshadow -Wstrict-prototypes -Wl,--no-entry -Wl,--strip-all -I$(DOCS_CORE)

$(BUILD)/docs_test_%.o: $(DOCS_TESTS)/%.c $(HEADERS) Makefile | $(BUILD)
	$(CC) $(CFLAGS) -I$(DOCS_CORE) -c $< -o $@

$(DOCS_SMOKE): $(DOCS_OBJECTS) $(SHARED) $(LINKER)
	$(DOCS_LINK)

docs-smoke: $(DOCS_SMOKE)
	$(DOCS_AUDIT) $(DOCS_SMOKE)
	sh $(DOCS_TESTS)/smoke.sh $(DOCS_SMOKE)

$(DOCS_WASM): $(DOCS_CORE)/doc.c $(DOCS_CLIENT)/doc_wasm.c $(DOCS_CORE)/doc.h Makefile | $(BUILD)
	$(CC) $(DOCS_WASM_FLAGS) $(foreach symbol,$(DOCS_EXPORTS),-Wl,--export=$(symbol)) $(filter %.c,$^) -o $@

$(DOCS_ASSETS): $(DOCS_CLIENT)/embed-assets.sh $(DOCS_CLIENT)/index.html $(DOCS_CLIENT)/app.js $(DOCS_CLIENT)/markdown.mjs $(DOCS_CLIENT)/visual.mjs $(DOCS_WASM) Makefile
	sh $(DOCS_CLIENT)/embed-assets.sh $(DOCS_CLIENT) $(DOCS_WASM) >$@.tmp && mv $@.tmp $@

$(BUILD)/docs_server_%.o: $(DOCS_SERVER_DIR)/%.c $(DOCS_SERVER_DIR)/docs_platform.h $(HEADERS) Makefile | $(BUILD)
	$(CC) $(CFLAGS) -I$(BUILD) -I$(DOCS_CORE) -c $< -o $@

$(BUILD)/docs_crypto_%.o: src/shared/crypto/%.c $(wildcard src/shared/crypto/*.h) $(HEADERS) Makefile | $(BUILD)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD)/docs_tls_%.o: src/shared/tls/%.c $(wildcard src/shared/tls/*.h) $(HEADERS) Makefile | $(BUILD)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD)/docs_server_server.o: $(DOCS_ASSETS)

$(DOCS_CORE_OBJECT): $(DOCS_CORE)/doc.c $(DOCS_CORE)/doc.h Makefile | $(BUILD)
	$(CC) $(CFLAGS) -c $< -o $@

$(DOCS_SERVER): $(DOCS_SERVER_OBJECTS) $(SHARED) $(LINKER)
	$(DOCS_LINK)

$(DOCS_TEST): $(DOCS_TEST_OBJECT) $(DOCS_CORE_OBJECT) $(SHARED) $(LINKER)
	$(DOCS_LINK)

$(DOCS_TEST_WASM): $(DOCS_CORE)/doc.c $(DOCS_TESTS)/check_core.c $(DOCS_CORE)/doc.h Makefile | $(BUILD)
	$(CC) $(DOCS_WASM_FLAGS) -Wl,--export=check_core $(filter %.c,$^) -o $@

docs: $(DOCS_SERVER)
	$(DOCS_AUDIT) $(DOCS_SERVER)

docs-check: docs $(DOCS_TEST) $(DOCS_TEST_WASM)
	$(DOCS_TEST)
	node $(DOCS_TESTS)/check_markdown.mjs
	node $(DOCS_TESTS)/check_sync.mjs $(DOCS_SERVER) $(DOCS_WASM) $(DOCS_TEST_WASM)
	node $(DOCS_TESTS)/check_concurrent.mjs $(DOCS_SERVER) $(DOCS_WASM)
	node $(DOCS_TESTS)/check_concurrent.mjs $(DOCS_SERVER) $(DOCS_WASM) --batch
	node $(DOCS_TESTS)/check_concurrent.mjs $(DOCS_SERVER) $(DOCS_WASM) --adaptive
	node $(DOCS_TESTS)/check_recovery.mjs $(DOCS_SERVER) $(PROFILE)

docs-browser-check: docs
	node $(DOCS_TESTS)/check_browser.mjs $(DOCS_SERVER)

docs-bench: docs
	node $(DOCS_TESTS)/bench.mjs $(DOCS_SERVER) $(DOCS_BENCH_ARGS)

$(DOCS_TLS_TEST): $(DOCS_TLS_TEST_OBJECT) $(DOCS_CRYPTO_OBJECTS) $(DOCS_TLS_OBJECTS) $(SHARED) $(LINKER)
	$(DOCS_LINK)

docs-tls-check: docs $(DOCS_TEST_WASM) $(DOCS_TLS_TEST)
	$(DOCS_TLS_TEST)
	sh $(DOCS_TESTS)/check_tls.sh $(DOCS_SERVER) $(DOCS_WASM) $(DOCS_TEST_WASM)
endif

ifeq ($(OS),macos)
LLVM_PROFDATA ?= $(if $(findstring /,$(CC)),$(dir $(CC)))llvm-profdata
ifeq ($(PGO),generate)
pgo-train: all audit
	LLVM_PROFDATA="$(LLVM_PROFDATA)" sh src/tools/pgo_train.sh "$(BUILD)" "$(PGO_DIR)"
else
pgo-train:
	$(MAKE) LTO=1 PGO=generate pgo-train
endif

linker-check: $(LINKER) $(LINKER_CHECK_OBJECTS)
	$(LTO_ENV) LTO="$(LTO)" LTO_LEVEL="$(OPTIMIZE)" sh src/linker/check.sh "$(LINKER_BUILD)"

HOSTED_CFLAGS := --target=$(TARGET) $(ARCH_FLAGS) $(OPT) -std=c11 -fPIE \
	-fstack-protector-strong -fno-builtin-memcpy \
	-Wall -Wextra -Werror -Wconversion -Wshadow -Wstrict-prototypes -Wvla
$(BUILD)/bench_hosted: src/tools/bench_hosted.c src/tools/bench_work.h | $(BUILD)
	$(CC) $(HOSTED_CFLAGS) -DRT_PROFILE='"$(PROFILE)"' $< -pthread -o $@

$(BUILD)/bench_primitives_hosted: src/tools/bench_primitives.c | $(BUILD)
	$(CC) $(HOSTED_CFLAGS) -fno-builtin -DBENCH_HOSTED -DRT_PROFILE='"$(PROFILE)"' $< -o $@

hosted-bench: $(BUILD)/bench_hosted $(BUILD)/bench_primitives_hosted

audit: all
	sh src/tools/audit_macos.sh $(LINKER) $(BINARIES)
else
hosted-bench:
	@echo 'hosted-bench currently requires native macOS ARM64.' >&2; exit 2

diagnostic-tools diagnostics diagnostics-check:
	@echo 'Runtime diagnostics currently require native macOS ARM64.' >&2; exit 2

$(BUILD)/%: $(BUILD)/tool_%.o $(SHARED)
	$(LD) $(LDFLAGS) $^ -o $@

audit: all
	@NM="$(NM)" READELF="$(READELF)" sh src/tools/audit.sh $(BINARIES)
endif

.PHONY: docs docs-bench docs-browser-check docs-check docs-smoke docs-tls-check
ifeq ($(DOCS_SMOKE),)
docs docs-bench docs-browser-check docs-check docs-smoke docs-tls-check:
	@echo '$@ currently requires LTO=0.' >&2; exit 2
endif

.PHONY: kernel kernel-run kernel-check kernel-net-check kernel-net-ap-check kernel-net-flow-check kernel-network-check kernel-churn-check kernel-boot-bench kernel-docs-check kernel-memory-check kernel-smp-check kernel-rtl8168-check
kernel kernel-run kernel-check kernel-net-check kernel-net-ap-check kernel-net-flow-check kernel-network-check kernel-churn-check kernel-boot-bench kernel-docs-check kernel-memory-check kernel-smp-check kernel-rtl8168-check:
	$(MAKE) -C src/projects/kernel $@

.PHONY: kernel-rtl815x-check
kernel-rtl815x-check:
	$(MAKE) -C src/projects/kernel $@

.PHONY: kernel-tcp-host-check kernel-tcp-fuzz kernel-tcp-ipv6-check
kernel-tcp-host-check kernel-tcp-fuzz kernel-tcp-ipv6-check:
	$(MAKE) -C src/projects/kernel $@

.PHONY: kernel-gnd-check kernel-gnd-run kernel-gnd-latency kernel-block-check
kernel-block-check:
	$(MAKE) -C src/projects/kernel $@

.PHONY: kernel-docs-tls-check kernel-docs-https-bench
kernel-docs-tls-check kernel-docs-https-bench:
	$(MAKE) -C src/projects/kernel $@ KERNEL_DOCS_TLS=1

kernel-gnd-check kernel-gnd-run kernel-gnd-latency:
	$(MAKE) -C src/projects/kernel $@ KERNEL_GND=1 $(if $(GND_SNAPSHOT),GND_SNAPSHOT="$(abspath $(GND_SNAPSHOT))")

.PHONY: kernel-minecraft-run kernel-minecraft-check
kernel-minecraft-run:
	$(MAKE) -C src/projects/kernel kernel-run KERNEL_MINECRAFT=1 KERNEL_NETWORK=minecraft

kernel-minecraft-check:
	$(MAKE) -C src/projects/kernel $@ KERNEL_MINECRAFT=1

cross:
	$(MAKE) OS=linux ARCH=x86_64 all audit
	$(MAKE) OS=linux ARCH=aarch64 all audit

check: all audit
	sh src/tools/check.sh "$(BUILD)" "$(ARCH)" 2000 4096

stress:
	$(MAKE) PROFILE=stress all audit
	sh src/tools/check.sh "$(subst /$(PROFILE),/stress,$(BUILD))" "$(ARCH)" 200000 200000

smoke: all audit
	sh src/tools/check.sh "$(BUILD)" "$(ARCH)" smoke

clean:
	rm -f $(EMU_BIN) $(EMU_TEST) $(EMU_OBJECTS) $(EMU_OBJECTS:.o=.d) $(BUILD)/emu_main.o $(BUILD)/emu_main.d $(BUILD)/emu_check.o $(BUILD)/emu_check.d $(EMU_MINI) $(BUILD)/emu_mini_guest.o $(EMU_BENCH_IMAGE) $(BUILD)/emu_bench_guest.o
	rm -f $(EMU_DIFF_IMAGE) $(BUILD)/emu_differential_guest.o $(EMU_BENCH_PAGES) $(BUILD)/emu_bench_pages.o
	rm -f $(EMU_BENCH_REP) $(BUILD)/emu_bench_rep.o
	rm -f $(EMU_SMALL_INITRD) $(BUILD)/emu_alpine_init $(BUILD)/emu_alpine_init.o
	rm -f $(EMU_SMP_INITRD) $(BUILD)/emu_alpine_smp_bench $(BUILD)/emu_alpine_smp_bench.o
	rm -f $(DOCS_SMOKE) $(DOCS_OBJECTS) $(DOCS_OBJECTS:.o=.d)
	rm -f $(DOCS_SERVER) $(DOCS_SERVER_OBJECTS) $(DOCS_SERVER_OBJECTS:.o=.d) $(DOCS_WASM) $(DOCS_ASSETS)
	rm -f $(DOCS_TEST) $(DOCS_TEST_WASM) $(DOCS_TEST_OBJECT) $(DOCS_TEST_OBJECT:.o=.d)
	rm -f $(DOCS_TLS_TEST) $(DOCS_TLS_TEST_OBJECT) $(DOCS_TLS_TEST_OBJECT:.o=.d)
	rm -f $(BINARIES) $(SCENARIO) $(BUILD)/tool_bench_scenarios.o $(BUILD)/tool_bench_scenarios.d $(BUILD)/bench_hosted $(BUILD)/bench_primitives_hosted $(SHARED) $(addprefix $(BUILD)/tool_,$(addsuffix .o,$(TOOLS))) \
		$(addprefix $(BUILD)/,$(addsuffix .d,$(SHARED_NAMES))) \
		$(addprefix $(BUILD)/tool_,$(addsuffix .d,$(TOOLS)))
ifeq ($(LTO),1)
	rm -f $(SHARED_BC) $(TOOL_BC) $(LTO_OBJECTS) \
		$(addsuffix .d,$(SHARED_BC) $(TOOL_BC)) \
		$(patsubst %.o,%.linked.bc,$(LTO_OBJECTS)) \
		$(patsubst %.o,%.internalized.bc,$(LTO_OBJECTS)) \
		$(patsubst %.o,%.roots,$(LTO_OBJECTS)) \
		$(patsubst %.o,%.optimized.bc,$(LTO_OBJECTS)) \
		$(patsubst %.o,%.profiled.bc,$(LTO_OBJECTS)) \
		$(patsubst %.o,%.pgo.log,$(LTO_OBJECTS)) \
		$(addsuffix .pgo-selection,$(LTO_OBJECTS)) \
		$(BUILD)/tool_bench_scenarios.bc $(BUILD)/tool_bench_scenarios.bc.d \
		$(BUILD)/tool_bench_scenarios.lto.o $(BUILD)/tool_bench_scenarios.linked.bc $(BUILD)/tool_bench_scenarios.internalized.bc $(BUILD)/tool_bench_scenarios.roots $(BUILD)/tool_bench_scenarios.optimized.bc \
		$(PGO_ROOTS) $(BUILD)/profile_macos.d $(BUILD)/pgo-selection $(BUILD)/pgo-selection.tmp
endif

include src/projects/emu/build.mk
include src/tools/conformance/check.mk
-include $(wildcard $(BUILD)/*.d) $(wildcard $(LINKER_BUILD)/*.d)
