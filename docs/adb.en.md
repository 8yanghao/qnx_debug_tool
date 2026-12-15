[English](adb.en.md) | [Chinese](adb.md)

# Minimal adb for QNX8

Connect to Android over TCP from QNX8, with `connect` and interactive/non-interactive `shell` support.
This is an independent C implementation of a subset of the AOSP ADB protocol, without Android base libraries, USB, or cryptography libraries.

## Prerequisites and scope

- Android must have traditional TCP adbd enabled, authentication disabled, and `shell_v2` support.
- Supports `connect`, `shell`, `devices`, `disconnect`, and `kill-server`.
- One device and one active shell at a time; successive shell sessions are supported. Run connect again after a disconnection.
- Does not support AUTH, TLS, wireless pairing, USB, mDNS, push/pull, install, or forward.
- No authentication or transport encryption; use only on an isolated development network. Not compatible with the full adb host-server protocol.

## Build and deploy

Run from the repository root:

```sh
source <qnx-sdp-root>/qnxsdp-env.sh
make qnx_adb
```

The output is `qnx_adb/build/adb`, targeting aarch64le by default. Its only dynamic dependencies are
QNX's own `libsocket.so.4`, `libc.so.6`, and `libgcc_s.so.1`. The top-level `make` also builds adb.

After configuring the project's shared `TARGET_HOST` / `TARGET_PASS` environment variables, deploy it separately with:

```sh
make -C qnx_adb deploy-bin
```

The program is deployed to `/tmp/adb`; qbt's libbacktrace/libunwind libraries do not need to be deployed with it.
Before updating a running version, run `/tmp/adb kill-server` on the target.

## Usage

```sh
/tmp/adb connect <Android-IP>:5555
/tmp/adb devices
/tmp/adb shell
/tmp/adb shell uname -a
/tmp/adb shell 'echo hello; exit 7'
/tmp/adb disconnect
/tmp/adb kill-server
```

- The default port is 5555; use `[IPv6]:port` for IPv6.
- With no command and a terminal as stdin, a PTY is requested by default; `-t` forces a PTY and `-T` disables it.
- Non-PTY mode writes stdout/stderr separately and returns the remote command's exit code. It supports piped stdin and EOF.
- Interactive mode supports Ctrl+C byte forwarding, window-size synchronization, and terminal restoration on exit.
- The default IPC directory is `/tmp/qadb-<uid>/`, owned by the current user with permissions 0700.
  `QADB_RUNTIME_DIR` overrides this directory; `QADB_TIMEOUT_MS` sets the network/protocol stall timeout,
  which defaults to 5000ms. Idle shells do not time out, and this timeout does not forcibly interrupt synchronous DNS resolution.

## Code structure

| File | Responsibility |
|---|---|
| `qnx_adb/src/main.c` | Command parsing, background server, private AF_UNIX IPC, worker management, and terminal handling |
| `qnx_adb/src/adb.c` | TCP/CNXN handshake, ADB flow control, fragmented I/O, and shell-v2 parsing |
| `qnx_adb/src/adb.h` | `qadb_remote` and the connect/shell/close interfaces |
| `qnx_adb/Makefile` | QNX build, deploy, and clean targets reusing `mk/qnx.mk` |

The first connect starts `adb --server` to retain the TCP connection; each shell creates a worker:

```text
QNX CLI → private AF_UNIX IPC → adb --server / shell worker → TCP → Android adbd
```

The outer layer uses CNXN for the handshake and OPEN/OKAY/WRTE/CLSE to open, acknowledge, transfer over,
and close streams. The inner shell-v2 layer carries stdin/stdout/stderr, exit codes, EOF, and window sizes.
The TCP connection remains open after a stream closes normally.
The implementation uses poll, nonblocking I/O, fixed-capacity queues, and incremental parsing to handle
short reads/writes, backpressure, and malformed messages.

## Emulator integration

If the emulator listens only on the PC's `127.0.0.1:5555`, forward it on the PC to an address reachable from QNX. For example:

```sh
socat TCP4-LISTEN:5555,bind=172.31.1.1,reuseaddr,fork,range=172.31.1.0/24 \
      TCP4:127.0.0.1:5555
```

On QNX, run `/tmp/adb connect 172.31.1.1:5555`. If a physical Android device directly exposes a reachable
TCP adbd, no PC relay is needed. The user has confirmed that this QNX → PC → Android emulator path works.

## License

`qnx_adb/` retains Apache-2.0; see [qnx_adb/LICENSE](../qnx_adb/LICENSE).
The protocol reference is [AOSP adb](https://android.googlesource.com/platform/packages/modules/adb/).
This repository does not include the full AOSP source, host test executables, or adb-specific CI.
