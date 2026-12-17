# QNX8 精简 adb

[简体中文](adb.md) | [English](adb.en.md)

在 QNX8 上通过 TCP 连接 Android，支持 `connect`、交互/非交互 `shell` 和 `root`。
参考 AOSP ADB 协议独立实现 C 子集，不引入 Android 基础库、USB 或加密库。

## 前提和范围

- Android 已开启传统 TCP adbd 并关闭认证；`shell` 功能需要 `shell_v2`。
- 支持 `connect`、`shell`、`root`、`devices`、`disconnect`、`kill-server`。
- 单设备、多个并发 shell；每个会话独立连接同一端点。控制连接断开后需重新 connect。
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
/tmp/adb -h
/tmp/adb connect <Android-IP>:5555
/tmp/adb devices
/tmp/adb shell
/tmp/adb shell uname -a
/tmp/adb root
/tmp/adb shell id
/tmp/adb shell 'echo hello; exit 7'
/tmp/adb disconnect
/tmp/adb kill-server
```

- 默认端口 5555；IPv6 使用 `[IPv6]:port`。
- 不带命令且 stdin 为终端时默认请求 PTY；`-t` 强制 PTY，`-T` 禁用 PTY。
- 非 PTY 模式分别输出 stdout/stderr，并返回远端命令退出码，支持 stdin 管道及 EOF。
- 交互模式支持 Ctrl+C 字节转发、窗口尺寸同步和退出后的终端恢复。
- 默认依次尝试 `/tmp/qadb-<uid>/`、`/var/qadb-<uid>/`、`当前目录/qadb-<uid>/`。
  创建、权限检查或写入检查失败时，stderr 明确打印路径和原因，再尝试下一处；
  全部失败则退出。目录必须由当前用户所有、权限为 0700，且不能是符号链接。
- 优先复用候选目录中已有的后台服务，避免 `/tmp` 恢复可写后产生另一实例。
  后台进程固定使用启动时选中的绝对路径。回退到当前目录后，后续命令应在相同
  工作目录执行；也可以显式设置 `QADB_RUNTIME_DIR` 指向该私有目录。
- `QADB_RUNTIME_DIR` 必须是绝对路径，指定后严格使用该目录；失败时打印原因，
  不再自动回退，以免误连其他实例。IPC 路径仍受 AF_UNIX 长度限制。
- `QADB_TIMEOUT_MS` 配置网络/协议停滞超时，默认 5000ms；空闲 shell 不超时，
  同步 DNS 解析不受该超时强制中断。

### 多个 shell 会话

connect 一次后，可以在多个 QNX 终端同时执行 `adb shell` 或 `adb shell 命令`。
每个会话使用独立 worker、TCP 连接和 ADB 握手，不让多个进程争抢同一条报文流。
一个会话退出、失败或取消，不影响其他会话；退出码、终端和输入输出各自独立。
并发数受目标机进程、文件描述符、内存及 Android 端连接资源限制。

- `disconnect` 和 `kill-server` 会终止本实例的全部 shell 会话。
- 有会话时仍可 connect 同一端点，但不能切换到其他设备；需先断开全部会话。
- `root` 在仍有 shell 会话时返回失败，避免重启 adbd 打断会话。
- 更新程序前先用旧版本执行 `kill-server`，否则请求仍会发给单会话后台进程。
- 所有终端使用同一个 `QADB_RUNTIME_DIR`；自动回退到当前目录时保持工作目录一致。

### 运行目录提示

`adb -h`、`adb --help` 和 `adb help` 都会显示 `QADB_RUNTIME_DIR` 的用途、
默认回退顺序、目录要求及设置示例。帮助在目录初始化之前显示，即使所有目录
都不可用，也能查看。默认路径全部失败时，会在逐项错误后打印同一设置提示；
显式指定的目录失败时也会提示，但不会自动切换到其他实例。
在当前 shell 中 export 该变量，确保后续命令使用同一个后台服务。

```sh
# Replace the path with a writable private directory; adb creates it if missing.
export QADB_RUNTIME_DIR=/path/to/private-dir
/tmp/adb connect <Android-IP>:5555
```

### adb root

先 connect，再执行 `/tmp/adb root`。它请求 Android 的 `root:` 服务，不是给 QNX
本地进程提权，也不会绕过 Android 的权限策略。通常需要 userdebug/eng 等允许
root 的 Android 构建；关闭 ADB 认证不等于允许 root。

- 已经是 root：打印 Android 响应，保留当前连接。
- 接受重启：等待旧 adbd 连接断开，再对原 IP/端口重连；成功后可以继续 shell。
- Android 拒绝或返回未知响应：打印响应并返回非零状态；正常关闭服务流时保留连接。
- 重连失败：返回非零状态，提示再次 connect；root 请求本身可能已经被 Android 接受。
- 有活动 shell 时拒绝 root，避免中断正在使用的会话。重启 adbd 会影响其他 ADB 客户端。

请求（含等待断开）和重连各使用一份 `QADB_TIMEOUT_MS` 时间预算，默认各 5000ms。
同步 DNS 解析仍不受强制中断。root 不执行 remount 或关闭 verity，不增加任何库依赖。
部署新版本前需要执行旧版 `kill-server`，以免命令仍交给不支持 root 的后台进程。

## 代码结构

| 文件 | 职责 |
|---|---|
| `qnx_adb/src/main.c` | 命令解析、后台服务、私有 AF_UNIX IPC、worker 管理和终端适配 |
| `qnx_adb/src/adb.c` | TCP/CNXN、ADB 流控、shell-v2 解析及 root 普通服务流和重连 |
| `qnx_adb/src/adb.h` | `qadb_remote` 及 connect/shell/root/close 接口 |
| `qnx_adb/Makefile` | 复用 `mk/qnx.mk` 的 QNX 编译、部署及清理入口 |

首次 connect 启动 `adb --server` 保存控制 TCP 连接；每次 shell 创建一个 worker，
另行握手建立独立的 TCP 连接：

```text
QNX CLI A → private IPC → shell worker A → TCP A → Android adbd
QNX CLI B → private IPC → shell worker B → TCP B → Android adbd
adb --server                            → control TCP → Android adbd
```

外层以 CNXN 握手，用 OPEN/OKAY/WRTE/CLSE 建流、确认、传输和关流；内层 shell-v2
承载 stdin/stdout/stderr、退出码、EOF 和窗口尺寸。shell 会话结束后关闭各自的
TCP 连接，后台控制连接保留，供设备管理和 root 使用。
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
