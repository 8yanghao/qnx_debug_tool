# qnx_debug_tool — 面向 QNX SDP 8.0 的进程调试工具集
#
# 用法 (需先 source <QNX SDP 根目录>/qnxsdp-env.sh):
#   make               # 编译 qbt 和 libqmd.so
#   make deploy        # 部署到 target (运行时库 + qbt + libqmd.so + 测试程序)
#   make test          # 单元测试 + 上板测试 (需要 target)
#   make test-unit     # 只跑 host 上的单元测试
#   make lint          # 代码风格检查 (black / ruff / clang-format / shellcheck)
#   make format        # 自动整理代码格式
#   make clean
#
# 部署和上板测试需要先设置 target 的登录信息:
#   export TARGET_HOST=root@<target-ip>
#   export TARGET_PASS=<密码>

TOOLS  := qnx_backtrace qmd
LINT_DIRS := qnx_backtrace qmd qnx_ftrace tests
C_SOURCES := qnx_backtrace/qbt.c qmd/qmd.c tests/qmd/*.c tests/qmd/*.cpp

# 目录名不能当普通前置条件 (目录总是"已是最新"), 要声明为 phony
.PHONY: $(TOOLS)
.PHONY: all deploy test test-unit lint format clean

all: $(TOOLS)

$(TOOLS):
	$(MAKE) -C $@

# qbt 的 Makefile 负责部署运行时库, qmd 只部署自己的库
deploy:
	$(MAKE) -C qnx_backtrace deploy
	$(MAKE) -C qmd deploy-bin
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
