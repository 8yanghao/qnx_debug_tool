# qbt — QNX process thread backtrace tool
#
# 用法:
#   make               # 编译 (默认 aarch64le, 需先 source qnxsdp-env.sh)
#   make ARCH=x86_64   # 交叉编译到 x86_64 target
#   make deploy        # 编译 + 部署运行时库 + 把 qbt 部署到 target
#   make deploy-libs   # 只部署运行时库 (target 重启后 /system/lib 会还原)
#   make deploy-bin    # 只部署 qbt
#   make test          # 在 target 上验证 qbt (测试代码在 ../tests/)
#   make clean

include ../mk/qnx.mk

# mk/qnx.mk 里的 check-env 排在前面, 这里重新指定默认目标
.DEFAULT_GOAL := all

BIN   := qbt
SRC   := qbt.c
# -g 保留调试信息, 便于 host 侧用 addr2line 定位到源码行
CFLAGS := -O2 -Wall -g
LDLIBS := -lbacktrace -lunwind-nto -lunwind-$(UNWIND_NAME) -lunwind

.PHONY: all deploy deploy-bin test clean

all: check-env $(BIN)

$(BIN): $(SRC)
	$(CC) $(CFLAGS) -o $@ $^ $(LDLIBS)

deploy: check-target deploy-libs deploy-bin

deploy-bin: check-target all
	$(SCP) $(BIN) $(TARGET_HOST):$(BIN_DIR)/$(BIN)
	$(SSH) "chmod +x $(BIN_DIR)/$(BIN)"
	@echo "deployed to $(TARGET_HOST):$(BIN_DIR)/$(BIN)"

test: check-target
	$(MAKE) -C ../tests test-qbt

clean:
	rm -f $(BIN)
