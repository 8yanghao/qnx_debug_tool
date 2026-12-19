# qmd — QNX malloc debug (LD_PRELOAD memory leak detection)
#
# Usage:
#   make               # Build libqmd.so (default aarch64le; first source qnxsdp-env.sh)
#   make deploy        # Deploy libqmd.so + runtime dependencies to target
#   make deploy-libs   # Deploy runtime libraries only (/system/lib resets on target reboot)
#   make deploy-bin    # Deploy libqmd.so only
#   make test-signal   # Verify SIGUSR2-triggered leak reports on target (test code in ../tests/)
#   make test-report-dir  # Verify the report directory and its fallback on target
#   make clean
#
# Run on target:
#   LD_PRELOAD=/tmp/libqmd.so QMD_OPTIONS="leak_track,backtrace=16,verbose" ./your-app
#   Report: /tmp/qmd.<pid>.txt, written on process exit or SIGUSR2
# Host-side symbolization:
#   python3 ../qnx_backtrace/qbt_symbolize.py --leaks /tmp/qmd.<pid>.txt

include ../mk/qnx.mk

# check-env appears first in mk/qnx.mk; override the default goal here
.DEFAULT_GOAL := all

LIB   := $(BUILD_DIR)/libqmd.so
SRC   := qmd.c
CFLAGS := -shared -fPIC -O2 -Wall -g
LDLIBS := -lbacktrace -lunwind

.PHONY: all deploy deploy-bin test-signal test-report-dir clean

all: check-env $(LIB)

$(LIB): $(SRC) | $(BUILD_DIR)
	$(CC) $(CFLAGS) -o $@ $^ $(LDLIBS)

deploy: check-target deploy-libs deploy-bin

deploy-bin: check-target all
	$(SCP) $(LIB) $(TARGET_HOST):$(BIN_DIR)/$(notdir $(LIB))
	@echo "deployed $(notdir $(LIB)) to $(TARGET_HOST):$(BIN_DIR)/$(notdir $(LIB))"

test-signal: check-target
	$(MAKE) -C ../tests test-signal

test-report-dir: check-target
	$(MAKE) -C ../tests test-report-dir

clean:
	rm -f $(LIB)
