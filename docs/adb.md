# QNX8 精简 adb

[简体中文](adb.md) | [English](adb.en.md)

在 QNX8 上通过 TCP 连接 Android，支持 `connect` 和交互/非交互 `shell`。
参考 AOSP ADB 协议独立实现 C 子集，不引入 Android 基础库、USB 或加密库。

## 前提和范围

- Android 已开启传统 TCP adbd、关闭认证，并支持 `shell_v2`。
- 支持 `connect`、`shell`、`devices`、`disconnect`、`kill-server`。
- 单设备、单活动 shell，支持连续执行；断连后需重新 connect。
- 不支持 AUTH、TLS、无线配对、USB、mDNS、push/pull、install、forward。
- 无认证、无传输加密，仅用于隔离开发网络；不兼容完整 adb 的 host-server 协议。

## 编译与部署

在仓库根目录执行：

```sh
source <QNX SDP 根目录>/qnxsdp-env.sh
make qnx_adb
```

产物为 `qnx_adb/build/adb`，默认架构 aarch64le。动态依赖仅有 QNX 自带的
`libsocket.so.4`、`libc.so.6`、`libgcc_s.so.1`。顶层 `make` 也会编译 adb。

配置项目统一的 `TARGET_HOST` / `TARGET_PASS` 环境变量后，可单独部署：

```sh
make -C qnx_adb deploy-bin
```

程序部署到 `/tmp/adb`，无需额外部署 qbt 的 libbacktrace/libunwind 库。
更新已运行的版本前，先在 target 执行 `/tmp/adb kill-server`。

## 使用

```sh
/tmp/adb connect <Android-IP>:5555
/tmp/adb devices
/tmp/adb shell
/tmp/adb shell uname -a
/tmp/adb shell 'echo hello; exit 7'
/tmp/adb disconnect
/tmp/adb kill-server
```

- 默认端口 5555；IPv6 使用 `[IPv6]:port`。
- 不带命令且 stdin 为终端时默认请求 PTY；`-t` 强制 PTY，`-T` 禁用 PTY。
- 非 PTY 模式分别输出 stdout/stderr，并返回远端命令退出码，支持 stdin 管道及 EOF。
- 交互模式支持 Ctrl+C 字节转发、窗口尺寸同步和退出后的终端恢复。
- 默认 IPC 目录 `/tmp/qadb-<uid>/`，由当前用户所有且权限为 0700。
  `QADB_RUNTIME_DIR` 可覆盖该目录；`QADB_TIMEOUT_MS` 配置网络/协议停滞超时，
  默认 5000ms，空闲 shell 不超时，同步 DNS 解析不受该超时强制中断。

## 代码结构

| 文件 | 职责 |
|---|---|
| `qnx_adb/src/main.c` | 命令解析、后台服务、私有 AF_UNIX IPC、worker 管理和终端适配 |
| `qnx_adb/src/adb.c` | TCP/CNXN 握手、ADB 流控、分片收发及 shell-v2 解析 |
| `qnx_adb/src/adb.h` | `qadb_remote` 及 connect/shell/close 接口 |
| `qnx_adb/Makefile` | 复用 `mk/qnx.mk` 的 QNX 编译、部署及清理入口 |

首次 connect 启动 `adb --server` 保存 TCP 连接，每次 shell 创建一个 worker：

```text
QNX CLI → 私有 AF_UNIX IPC → adb --server / shell worker → TCP → Android adbd
```

外层以 CNXN 握手，用 OPEN/OKAY/WRTE/CLSE 建流、确认、传输和关流；内层 shell-v2
承载 stdin/stdout/stderr、退出码、EOF 和窗口尺寸。正常关流后保留 TCP 连接。
实现使用 poll、非阻塞 I/O、固定容量队列及增量解析，处理短读写、背压和错误报文。

## 模拟器联调

模拟器只监听 PC 的 `127.0.0.1:5555` 时，在 PC 上转发到 QNX 可达的地址。例如：

```sh
socat TCP4-LISTEN:5555,bind=172.31.1.1,reuseaddr,fork,range=172.31.1.0/24 \
      TCP4:127.0.0.1:5555
```

QNX 执行 `/tmp/adb connect 172.31.1.1:5555`。实际 Android 若直接提供可达的
TCP adbd，无需 PC 中转。用户已确认该 QNX → PC → Android 模拟器链路验证正常。

## 许可

`qnx_adb/` 保留 Apache-2.0，见 [qnx_adb/LICENSE](../qnx_adb/LICENSE)。
协议参考 [AOSP adb](https://android.googlesource.com/platform/packages/modules/adb/)，
本仓库不包含完整 AOSP 源码、host 测试执行体或 adb 专用 CI。
