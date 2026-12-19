# tests — Test programs and cases for qmd / qbt
#
# Test programs are built in ../build/ (see BUILD_DIR in mk/qnx.mk) and deployed to /tmp on target.
#
# Usage (first source qnxsdp-env.sh and export TARGET_HOST / TARGET_PASS):
#   make               # Build test programs
#   make deploy        # Build + deploy test programs to target
#   make test-unit     # Host unit tests (qbt_symbolize.py, qnx_ftrace.py); no target needed
#   make test-qbt      # Verify qbt backtraces and symbolization on target (4 cases)
#   make test-signal   # Verify qmd SIGUSR2 leak reports on target
#   make test-report-dir  # Verify where qmd writes its report on target (4 cases)
#   make test          # All of the above
#   make clean
#
# On-target tests require qbt and libqmd.so to be deployed already:
#   Run make deploy in qnx_backtrace/ and qmd/, respectively

include ../mk/qnx.mk

# check-env appears first in mk/qnx.mk; override the default goal here
.DEFAULT_GOAL := all

BUILD       := $(BUILD_DIR)
BINS        := qmd_test qmd_test_cxx bt_self_test
BIN_TARGETS := $(addprefix $(BUILD)/,$(BINS))
TEST_DIRS   := qnx_backtrace qnx_ftrace

# -O0: prevent GCC from eliminating unused test allocations
CFLAGS_C   := -O0 -Wall -g
# Use -O2 for C++ tests (closer to real programs). Do not add -fomit-frame-pointer: it truncates call stacks
CFLAGS_CXX := -O2 -Wall -g
CFLAGS_SELF := -O0 -Wall -g

.PHONY: all deploy test test-unit test-qbt test-signal test-report-dir clean

all: check-env $(BIN_TARGETS)

$(BUILD)/qmd_test: qmd/qmd_test.c | $(BUILD)
	$(CC) $(CFLAGS_C) -o $@ $<

$(BUILD)/qmd_test_cxx: qmd/qmd_test_cxx.cpp | $(BUILD)
	$(CXX) $(CFLAGS_CXX) -o $@ $<

# Verify local backtracing of the current thread (unw_backtrace)
$(BUILD)/bt_self_test: qmd/bt_self_test.c | $(BUILD)
	$(CC) $(CFLAGS_SELF) -o $@ $< -lunwind

deploy: check-target all
	$(SCP) $(BIN_TARGETS) $(TARGET_HOST):$(BIN_DIR)/
	$(SSH) "cd $(BIN_DIR) && chmod +x $(BINS)"
	@echo "deployed $(BINS) to $(TARGET_HOST):$(BIN_DIR)"

test-unit:
	@for d in $(TEST_DIRS); do \
		python3 -B -m unittest discover -s $$d -p 'test_*.py' || exit 1; \
	done

test-qbt: check-target deploy
	./qnx_backtrace/qbt_test.sh

test-signal: check-target deploy
	./qmd/qmd_sig_test.sh

test-report-dir: check-target deploy
	./qmd/qmd_report_dir_test.sh

test: test-unit test-qbt test-signal test-report-dir

clean:
	rm -f $(BIN_TARGETS)
