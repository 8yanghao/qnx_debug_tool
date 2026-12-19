# qnx.mk — Shared definitions for per-directory Makefiles
#
# Provides:
#   Variables    ARCH / CC / CXX (QNX cross-toolchain), TARGET_HOST, TARGET_PASS
#                BUILD_DIR    Directory every binary is built in (<repo>/build by default)
#   Targets      check-env      Check QNX SDK environment variables (required by qcc)
#                check-target   Check target login details (for deployment and on-target tests)
#                deploy-libs    Deploy libbacktrace / libunwind-* runtime libraries to target
#   SSH / SCP    Commands to log in to target through sshpass
#
# Usage: add include ../mk/qnx.mk to a subdirectory Makefile
#
# Target login details come only from environment variables (not hardcoded):
#   export TARGET_HOST=root@<target-ip>
#   export TARGET_PASS=<password>

ARCH  ?= aarch64le
CC    := qcc -Vgcc_nto$(ARCH)
CXX   := qcc -Vgcc_nto$(ARCH)_cxx

# Build directory for tools and test programs on the host (one directory for the
# whole repository; override with make BUILD_DIR=<dir>)
BUILD_ROOT := $(abspath $(dir $(lastword $(MAKEFILE_LIST)))..)
# Shown as build/ from the repository root and as ../build/ from a tool directory
BUILD_DIR  ?= $(if $(filter-out $(BUILD_ROOT),$(CURDIR)),../)build

# Target directory for tools and test programs
BIN_DIR := /tmp
# Target system library directory (reset on reboot)
LIB_DIR := /system/lib

# Runtime dependencies (from the SDK; absent from the minimal target boot image)
# Architecture in library names has no endianness suffix (aarch64le -> aarch64)
UNWIND_NAME := $(patsubst %le,%,$(ARCH))
# The SONAME symlink for libunwind-aarch64.so.8.2.0 is libunwind-aarch64.so.8
UNWIND_ARCH := libunwind-$(UNWIND_NAME).so.8.2.0
UNWIND_LINK := $(patsubst %.2.0,%,$(UNWIND_ARCH))
TARGET_LIBS := $(QNX_TARGET)/$(ARCH)/lib/libbacktrace.so.1 \
               $(QNX_TARGET)/$(ARCH)/usr/lib/libunwind-nto.so.0.0.0 \
               $(QNX_TARGET)/$(ARCH)/usr/lib/$(UNWIND_ARCH)

.PHONY: check-env check-target deploy-libs

# Order-only prerequisite of every binary: creates the build directory when missing
$(BUILD_DIR):
	mkdir -p $@

check-env:
ifndef QNX_HOST
	$(error QNX_HOST 未设置, 先执行: source <QNX SDP 根目录>/qnxsdp-env.sh)
endif

# sshpass -e reads the password from SSHPASS (exported to deployment commands, not shown on the command line)
export SSHPASS := $(TARGET_PASS)

check-target: check-env
ifndef TARGET_HOST
	$(error TARGET_HOST 未设置, 例如: export TARGET_HOST=root@<target-ip>)
endif
ifndef TARGET_PASS
	$(error TARGET_PASS 未设置, 例如: export TARGET_PASS=<密码>)
endif

SSH = sshpass -e ssh -o StrictHostKeyChecking=no $(TARGET_HOST)
SCP = sshpass -e scp -o StrictHostKeyChecking=no

# /system/lib is reset when the target reboots; redeploy these libraries
deploy-libs: check-target
	$(SCP) $(TARGET_LIBS) $(TARGET_HOST):$(LIB_DIR)/
	$(SSH) "cd $(LIB_DIR) && \
		ln -sf libunwind-nto.so.0.0.0 libunwind-nto.so.0 && \
		ln -sf $(UNWIND_ARCH) $(UNWIND_LINK)"
	@echo "runtime libs deployed to $(TARGET_HOST):$(LIB_DIR)"
