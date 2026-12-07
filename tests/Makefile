# tests — qmd / qbt 的测试程序和测试用例
#
# 测试程序编译到 build/ 目录, 部署到 target 的 /tmp。
#
# 用法 (需先 source qnxsdp-env.sh, 并 export TARGET_HOST / TARGET_PASS):
#   make               # 编译测试程序
#   make deploy        # 编译 + 部署测试程序到 target
#   make test-unit     # host 上的单元测试 (qbt_symbolize.py, qnx_ftrace.py), 不需要 target
#   make test-qbt      # 在 target 上验证 qbt 的回溯和符号化 (4 个用例)
#   make test-signal   # 在 target 上验证 qmd 的 SIGUSR2 泄漏报告
#   make test          # 以上全部
#   make clean
#
# 上板测试要求 target 上已经部署过 qbt 和 libqmd.so:
#   在 qnx_backtrace/ 和 qmd/ 下分别执行 make deploy

include ../mk/qnx.mk

# mk/qnx.mk 里的 check-env 排在前面, 这里重新指定默认目标
.DEFAULT_GOAL := all

BUILD       := build
BINS        := qmd_test qmd_test_cxx bt_self_test
BIN_TARGETS := $(addprefix $(BUILD)/,$(BINS))
TEST_DIRS   := qnx_backtrace qnx_ftrace

# -O0: 防止 GCC 消除测试用的死分配
CFLAGS_C   := -O0 -Wall -g
# C++ 测试用 -O2 (接近真实程序)。不要加 -fomit-frame-pointer: 会让调用栈提前截断
CFLAGS_CXX := -O2 -Wall -g
CFLAGS_SELF := -O0 -Wall -g

.PHONY: all deploy test test-unit test-qbt test-signal clean

all: check-env $(BIN_TARGETS)

$(BUILD):
	mkdir -p $(BUILD)

$(BUILD)/qmd_test: qmd/qmd_test.c | $(BUILD)
	$(CC) $(CFLAGS_C) -o $@ $<

$(BUILD)/qmd_test_cxx: qmd/qmd_test_cxx.cpp | $(BUILD)
	$(CXX) $(CFLAGS_CXX) -o $@ $<

# 验证当前线程自回溯 (unw_backtrace)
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

test: test-unit test-qbt test-signal

clean:
	rm -rf $(BUILD)
