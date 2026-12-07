# qmd — QNX malloc debug (LD_PRELOAD 内存泄漏检测)
#
# 用法:
#   make               # 编译 libqmd.so (默认 aarch64le, 需先 source qnxsdp-env.sh)
#   make deploy        # 部署 libqmd.so + 运行时依赖库到 target
#   make deploy-libs   # 只部署运行时库 (target 重启后 /system/lib 会还原)
#   make deploy-bin    # 只部署 libqmd.so
#   make test-signal   # 在 target 上验证 SIGUSR2 触发的泄漏报告 (测试代码在 ../tests/)
#   make clean
#
# target 上运行:
#   LD_PRELOAD=/tmp/libqmd.so QMD_OPTIONS="leak_track,backtrace=16,verbose" ./your-app
#   报告: /tmp/qmd.<pid>.txt, 进程退出或收到 SIGUSR2 时写出
# host 侧符号化:
#   python3 ../qnx_backtrace/qbt_symbolize.py --leaks /tmp/qmd.<pid>.txt

include ../mk/qnx.mk

# mk/qnx.mk 里的 check-env 排在前面, 这里重新指定默认目标
.DEFAULT_GOAL := all

LIB   := libqmd.so
SRC   := qmd.c
CFLAGS := -shared -fPIC -O2 -Wall -g
LDLIBS := -lbacktrace -lunwind

.PHONY: all deploy deploy-bin test-signal clean

all: check-env $(LIB)

$(LIB): $(SRC)
	$(CC) $(CFLAGS) -o $@ $^ $(LDLIBS)

deploy: check-target deploy-libs deploy-bin

deploy-bin: check-target all
	$(SCP) $(LIB) $(TARGET_HOST):$(BIN_DIR)/$(LIB)
	@echo "deployed $(LIB) to $(TARGET_HOST):$(BIN_DIR)/$(LIB)"

test-signal: check-target
	$(MAKE) -C ../tests test-signal

clean:
	rm -f $(LIB)
