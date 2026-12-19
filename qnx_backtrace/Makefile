# qbt — QNX process thread backtrace tool
#
# Usage:
#   make               # Build (default aarch64le; first source qnxsdp-env.sh)
#   make ARCH=x86_64   # Cross-compile for an x86_64 target
#   make deploy        # Build + deploy runtime libraries + deploy qbt to target
#   make deploy-libs   # Deploy runtime libraries only (/system/lib resets on target reboot)
#   make deploy-bin    # Deploy qbt only
#   make test          # Verify qbt on target (test code in ../tests/)
#   make clean

include ../mk/qnx.mk

# check-env appears first in mk/qnx.mk; override the default goal here
.DEFAULT_GOAL := all

BIN   := $(BUILD_DIR)/qbt
SRC   := qbt.c
# -g retains debug information for host-side source-line lookup with addr2line
CFLAGS := -O2 -Wall -g
LDLIBS := -lbacktrace -lunwind-nto -lunwind-$(UNWIND_NAME) -lunwind

.PHONY: all deploy deploy-bin test clean

all: check-env $(BIN)

$(BIN): $(SRC) | $(BUILD_DIR)
	$(CC) $(CFLAGS) -o $@ $^ $(LDLIBS)

deploy: check-target deploy-libs deploy-bin

deploy-bin: check-target all
	$(SCP) $(BIN) $(TARGET_HOST):$(BIN_DIR)/$(notdir $(BIN))
	$(SSH) "chmod +x $(BIN_DIR)/$(notdir $(BIN))"
	@echo "deployed to $(TARGET_HOST):$(BIN_DIR)/$(notdir $(BIN))"

test: check-target
	$(MAKE) -C ../tests test-qbt

clean:
	rm -f $(BIN)
