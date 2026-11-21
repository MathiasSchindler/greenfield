ifneq ($(filter-out off,$(PGO)),)
$(error Tutorial examples require PGO=off; the benchmark profiles do not describe these programs)
endif

include Makefile

.DEFAULT_GOAL := tutorial
TUTORIAL_NAMES := hello memory recovery parallel stream
TUTORIAL_BINARIES := $(addprefix $(BUILD)/tutorial_,$(TUTORIAL_NAMES))
TUTORIAL_OBJECTS := $(addprefix $(BUILD)/tool_tutorial_,$(addsuffix .o,$(TUTORIAL_NAMES)))
TUTORIAL_BITCODE := $(addprefix $(BUILD)/tool_tutorial_,$(addsuffix .bc,$(TUTORIAL_NAMES)))
TUTORIAL_LTO := $(addprefix $(BUILD)/tool_tutorial_,$(addsuffix .lto.o,$(TUTORIAL_NAMES)))

.SECONDARY: $(TUTORIAL_OBJECTS) $(TUTORIAL_BITCODE) $(TUTORIAL_LTO)
.PHONY: tutorial tutorial-audit tutorial-check tutorial-clean

tutorial: $(TUTORIAL_BINARIES)

$(BUILD)/tool_tutorial_%.o: docs/tutorial/examples/%.c $(HEADERS) docs/tutorial/Makefile Makefile | $(BUILD)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD)/tool_tutorial_%.bc: docs/tutorial/examples/%.c $(HEADERS) docs/tutorial/Makefile Makefile | $(BUILD)
	$(CC) $(CFLAGS) -flto=full -MF $@.d -c $< -o $@

tutorial-audit: tutorial
ifeq ($(OS),macos)
	sh src/tools/audit_macos.sh $(TUTORIAL_BINARIES)
else
	NM="$(NM)" READELF="$(READELF)" sh src/tools/audit.sh $(TUTORIAL_BINARIES)
endif

tutorial-check: tutorial-audit
	sh docs/tutorial/check.sh "$(BUILD)" "$(OS)" "$(ARCH)"

tutorial-clean:
	rm -f $(TUTORIAL_BINARIES) $(TUTORIAL_OBJECTS) $(TUTORIAL_OBJECTS:.o=.d) \
		$(TUTORIAL_BITCODE) $(addsuffix .d,$(TUTORIAL_BITCODE)) $(TUTORIAL_LTO) \
		$(foreach suffix,linked.bc internalized.bc optimized.bc roots,$(addsuffix .$(suffix),$(TUTORIAL_LTO:.o=)))
