[English](adb.en.md) | [Chinese](adb.md)

# Minimal adb for QNX8

Connect to Android over TCP from QNX8, with `connect`, interactive/non-interactive `shell`, and `root` support.
This is an independent C implementation of a subset of the AOSP ADB protocol, without Android base libraries, USB, or cryptography libraries.

## Prerequisites and scope

- Android must have traditional TCP adbd enabled and authentication disabled; `shell` requires `shell_v2`.
- Supports `connect`, `shell`, `root`, `devices`, `disconnect`, and `kill-server`.
- One selected device with multiple concurrent shells; each session connects independently to the same endpoint. Run connect again if the control connection disconnects.
- Does not support AUTH, TLS, wireless pairing, USB, mDNS, push/pull, install, or forward.
- No authentication or transport encryption; use only on an isolated development network. Not compatible with the full adb host-server protocol.

## Build and deploy

Run from the repository root:

```sh
source <qnx-sdp-root>/qnxsdp-env.sh
make qnx_adb
```

The output is `build/adb` in the repository root, targeting aarch64le by default. Its only dynamic dependencies are
QNX's own `libsocket.so.4`, `libc.so.6`, and `libgcc_s.so.1`. The top-level `make` also builds adb.

After configuring the project's shared `TARGET_HOST` / `TARGET_PASS` environment variables, deploy it separately with:

```sh
make -C qnx_adb deploy-bin
```

The program is deployed to `/tmp/adb`; qbt's libbacktrace/libunwind libraries do not need to be deployed with it.
Before updating a running version, run `/tmp/adb kill-server` on the target.

## Usage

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

- The default port is 5555; use `[IPv6]:port` for IPv6.
- With no command and a terminal as stdin, a PTY is requested by default; `-t` forces a PTY and `-T` disables it.
- Non-PTY mode writes stdout/stderr separately and returns the remote command's exit code. It supports piped stdin and EOF.
- Interactive mode supports Ctrl+C byte forwarding, window-size synchronization, and terminal restoration on exit.
- Try `/tmp/qadb-<uid>/`, `/var/qadb-<uid>/`, then `./qadb-<uid>/` in that order.
  Creation, permission-check, or write-check failures print the full path and reason
  to stderr before trying the next location. Exit if none is usable. Each private
  directory must be owned by the current user, mode 0700, and not a symlink.
- Reuse a running server in any candidate directory before creating a new instance,
  even if `/tmp` has become writable again. Pin the server to its selected absolute
  path. After a current-directory fallback, run later commands from the same working
  directory or set `QADB_RUNTIME_DIR` explicitly to that private directory.
- An explicit `QADB_RUNTIME_DIR` must be absolute and is strict: report failures
  without automatic fallback to avoid selecting another instance. AF_UNIX path
  length limits still apply.
- `QADB_TIMEOUT_MS` sets the network/protocol stall timeout, defaulting to 5000ms.
  Idle shells do not time out; synchronous DNS resolution is not forcibly interrupted.

### Multiple shell sessions

After connecting once, run `adb shell` or `adb shell COMMAND` concurrently from
multiple QNX terminals. Each session owns a worker, TCP connection, and ADB
handshake; workers never compete for a shared packet stream. Exiting, failing,
or canceling one session does not affect the others. Input/output, terminal
state, and exit status are independent. Concurrency is limited by process,
file-descriptor, memory, and Android connection resources.

- `disconnect` and `kill-server` terminate all shell sessions in this instance.
- While sessions exist, connect may select the same endpoint but cannot switch
  devices. Disconnect all sessions first to change the endpoint.
- Root returns failure while any shell session exists to avoid restarting adbd
  underneath a session.
- Stop the old server with kill-server before replacing the binary; otherwise
  requests still reach the single-session server.
- Use the same `QADB_RUNTIME_DIR` across terminals. Keep the same working
  directory when automatic fallback selected the current directory.

### Runtime directory guidance

`adb -h`, `adb --help`, and `adb help` explain `QADB_RUNTIME_DIR`, the default
fallback order, directory requirements, and an example override. Help is displayed
before runtime-directory setup, so it remains available even if no directory is
usable. When all default locations fail, the per-path errors are followed by the
same override guidance. An invalid explicit directory also prints guidance but
does not silently switch to another instance. Export the variable in the current
shell so subsequent commands use the same background server.

```sh
# Replace the path with a writable private directory; adb creates it if missing.
export QADB_RUNTIME_DIR=/path/to/private-dir
/tmp/adb connect <Android-IP>:5555
```

### adb root

Run `/tmp/adb root` after connect. It requests Android's `root:` service; it does
not elevate the local QNX process or bypass Android policy. Android must permit
root, usually on a userdebug/eng build. Disabling ADB authentication does not
necessarily permit root.

- Already root: print Android's response and keep the connection.
- Restart accepted: wait for the old adbd connection to close, then reconnect to
  the original IP/port. Shell can continue after successful reconnection.
- Rejected or unrecognized response: print the response and return a nonzero
  status. A clean service-stream closure preserves the connection.
- Reconnection failure: return a nonzero status and ask the user to connect again;
  Android may already have accepted the root request.
- Reject root while a shell is active. Restarting adbd also affects other ADB clients.

The request (including waiting for disconnection) and reconnection each have a
separate `QADB_TIMEOUT_MS` budget, defaulting to 5000ms per phase. Synchronous DNS
resolution is still not forcibly interrupted. Root does not remount filesystems,
disable verity, or add library dependencies. Stop the old background server
with kill-server before deploying the new binary so it can recognize the command.

## Code structure

| File | Responsibility |
|---|---|
| `qnx_adb/src/main.c` | Command parsing, background server, private AF_UNIX IPC, worker management, and terminal handling |
| `qnx_adb/src/adb.c` | TCP/CNXN, flow control, shell-v2 parsing, and plain root service/reconnection |
| `qnx_adb/src/adb.h` | `qadb_remote` and the connect/shell/root/close interfaces |
| `qnx_adb/Makefile` | QNX build, deploy, and clean targets reusing `mk/qnx.mk` |

The first connect starts `adb --server` to retain a control TCP connection. Each
shell starts a worker that establishes its own TCP connection and handshake:

```text
QNX CLI A → private IPC → shell worker A → TCP A → Android adbd
QNX CLI B → private IPC → shell worker B → TCP B → Android adbd
adb --server                            → control TCP → Android adbd
```

The outer layer uses CNXN for the handshake and OPEN/OKAY/WRTE/CLSE to open, acknowledge, transfer over,
and close streams. The inner shell-v2 layer carries stdin/stdout/stderr, exit codes, EOF, and window sizes.
Each shell closes its TCP connection on completion; the background control
connection remains available for device management and root.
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
