define conformance_scan
	@set -eu; tmp=$$(mktemp); trap 'rm -f "$$tmp"' EXIT HUP INT TERM; \
	resource=$$($(CC) -print-resource-dir); status=0; \
	for file in $(1); do \
		case "$$file" in *.S) kind=asm;; *) kind=c;; esac; \
		$(CC) $(foreach flag,$(filter-out -MMD -MP,$(2)),$(if $(filter -I%,$(flag)),-I$(abspath $(patsubst -I%,%,$(flag))),$(flag))) \
			-E -nostdinc -isystem "$$resource/include" "$$file" -o "$$tmp"; \
		"$(abspath $(CONFORMANCE))" source "$$tmp" "$$kind" "$(abspath $(if $(ROOT),$(ROOT),.))" || status=1; \
	done; \
	test "$$status" -eq 0
endef
