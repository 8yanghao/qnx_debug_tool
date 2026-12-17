# Minimal QNX8 adb: unauthenticated TCP connect, shell and root.
include ../mk/qnx.mk
.DEFAULT_GOAL := all

BUILD := build
BIN := $(BUILD)/adb
SOURCES := src/main.c src/adb.c
HEADERS := src/adb.h
WARNINGS := -Wall -Wextra -Werror -Wpedantic
COMMON := -std=c11 -Isrc $(WARNINGS)

.PHONY: all deploy deploy-bin clean
all: check-env $(BIN)

$(BIN): $(SOURCES) $(HEADERS) Makefile ../mk/qnx.mk | check-env
	mkdir -p $(@D)
	$(CC) -D_QNX_SOURCE $(COMMON) $(CFLAGS) -O2 -g $(SOURCES) -o $@ $(LDFLAGS) -lsocket

# Deploy adb only; qbt libbacktrace/libunwind runtime libraries are not required.
deploy: deploy-bin
deploy-bin: check-target all
	$(SCP) $(BIN) $(TARGET_HOST):$(BIN_DIR)/adb
	$(SSH) "chmod +x $(BIN_DIR)/adb"
	@echo "deployed adb to $(TARGET_HOST):$(BIN_DIR)/adb"

clean:
	rm -rf $(BUILD)
