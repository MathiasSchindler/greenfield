ROOT := ../../..
BUILD ?= $(ROOT)/build/gnd
DUMP ?= $(ROOT)/data/gnd/authorities-gnd_lds.rdf.gz
INDEX ?= $(BUILD)/gnd.gnd
PORT ?= 18084

.PHONY: all importer server index serve check
all: importer server

importer:
	$(MAKE) -C $(ROOT) gnd-install-importer GND_INSTALL="$(abspath $(BUILD)/gnd-import)"

index: importer
	"$(BUILD)/gnd-import" "$(DUMP)" "$(INDEX)"

server:
	$(MAKE) -C $(ROOT) gnd-install-server GND_INSTALL="$(abspath $(BUILD)/gnd-server)"

serve: server
	WORKERS=$${GND_WORKERS:-$${WORKERS:-4}} "$(BUILD)/gnd-server" "$(INDEX)" "$(PORT)"

check: importer server
	node check.mjs "$(BUILD)/gnd-import" "$(BUILD)/gnd-server"
