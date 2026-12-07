# qnx.mk — 各目录 Makefile 的公共部分
#
# 提供的内容:
#   变量          ARCH / CC / CXX (QNX 交叉工具链), TARGET_HOST, TARGET_PASS
#   目标          check-env      检查 QNX SDK 环境变量 (qcc 需要)
#                 check-target   检查 target 的登录信息 (部署和上板测试需要)
#                 deploy-libs    把 libbacktrace / libunwind-* 运行时库部署到 target
#   SSH / SCP     通过 sshpass 登录 target 的命令
#
# 用法: 在子目录的 Makefile 里写  include ../mk/qnx.mk
#
# target 登录信息只从环境变量读取 (不写在代码里):
#   export TARGET_HOST=root@<target-ip>
#   export TARGET_PASS=<密码>

ARCH  ?= aarch64le
CC    := qcc -Vgcc_nto$(ARCH)
CXX   := qcc -Vgcc_nto$(ARCH)_cxx

# target 上存放工具和测试程序的目录
BIN_DIR := /tmp
# target 上的系统库目录 (重启后还原)
LIB_DIR := /system/lib

# 运行时依赖库 (从 SDK 取; target 的精简 boot 镜像里没有)
# 库名里的架构不带字节序后缀 (aarch64le -> aarch64)
UNWIND_NAME := $(patsubst %le,%,$(ARCH))
# libunwind-aarch64.so.8.2.0 的 SONAME 链接名是 libunwind-aarch64.so.8
UNWIND_ARCH := libunwind-$(UNWIND_NAME).so.8.2.0
UNWIND_LINK := $(patsubst %.2.0,%,$(UNWIND_ARCH))
TARGET_LIBS := $(QNX_TARGET)/$(ARCH)/lib/libbacktrace.so.1 \
               $(QNX_TARGET)/$(ARCH)/usr/lib/libunwind-nto.so.0.0.0 \
               $(QNX_TARGET)/$(ARCH)/usr/lib/$(UNWIND_ARCH)

.PHONY: check-env check-target deploy-libs

check-env:
ifndef QNX_HOST
	$(error QNX_HOST 未设置, 先执行: source <QNX SDP 根目录>/qnxsdp-env.sh)
endif

# sshpass -e 从环境变量 SSHPASS 读密码 (导出给部署命令, 不会出现在命令行里)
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

# target 重启后 /system/lib 会还原, 需要重新部署这些库
deploy-libs: check-target
	$(SCP) $(TARGET_LIBS) $(TARGET_HOST):$(LIB_DIR)/
	$(SSH) "cd $(LIB_DIR) && \
		ln -sf libunwind-nto.so.0.0.0 libunwind-nto.so.0 && \
		ln -sf $(UNWIND_ARCH) $(UNWIND_LINK)"
	@echo "runtime libs deployed to $(TARGET_HOST):$(LIB_DIR)"
