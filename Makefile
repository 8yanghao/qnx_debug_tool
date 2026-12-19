# qnx_debug_tool — Process debugging tools for QNX SDP 8.0
#
# Usage (first source <QNX SDP root>/qnxsdp-env.sh):
#   make               # Build qbt, libqmd.so and adb
#   make deploy        # Deploy to target (runtime libraries + qbt + libqmd.so + adb + test programs)
#   make test          # Unit tests + on-target tests (requires a target)
#   make test-unit     # Run host unit tests only
#   make lint          # Code style checks (black / ruff / clang-format / shellcheck)
#   make format        # Format code automatically
#   make clean         # Remove build/
#
# Binaries (qbt, libqmd.so, adb and the test programs) are built in build/.
#
# Set target login details before deployment or on-target tests:
#   export TARGET_HOST=root@<target-ip>
#   export TARGET_PASS=<password>

TOOLS  := qnx_backtrace qmd qnx_adb
LINT_DIRS := qnx_backtrace qmd qnx_ftrace tests
C_SOURCES := qnx_backtrace/qbt.c qmd/qmd.c tests/qmd/*.c tests/qmd/*.cpp

include mk/qnx.mk
.DEFAULT_GOAL := all

# Directory names cannot be normal prerequisites (always "up to date"); declare them phony
.PHONY: $(TOOLS)
.PHONY: all deploy test test-unit lint format clean

all: $(TOOLS)

$(TOOLS):
	$(MAKE) -C $@

# The qbt Makefile deploys runtime libraries; qmd deploys only its own library
deploy:
	$(MAKE) -C qnx_backtrace deploy
	$(MAKE) -C qmd deploy-bin
	$(MAKE) -C qnx_adb deploy-bin
	$(MAKE) -C tests deploy

test:
	$(MAKE) -C tests test

test-unit:
	$(MAKE) -C tests test-unit

lint:
	ruff check $(LINT_DIRS)
	black --check $(LINT_DIRS)
	clang-format --dry-run --Werror $(C_SOURCES)
	shellcheck tests/*/*.sh

format:
	ruff check --fix $(LINT_DIRS)
	black $(LINT_DIRS)
	clang-format -i $(C_SOURCES)

clean:
	for d in $(TOOLS) tests; do $(MAKE) -C $$d clean; done
	rm -rf $(BUILD_DIR)
