#!/usr/bin/env bash
# qbt_test.sh — Verify qbt thread backtraces and host symbolization with C++
#
# The target is qmd_test_cxx in hold mode, stopped inside a fixed call chain:
#     _start <- main <- hold_outer() <- hold_middle() <- hold_inner()
# It stays there until killed; qbt should capture these five frames at any time.
#
# Cases:
#   1. An unstripped ELF on the target:
#      qbt -c -f  Prints function names; host preserves and demangles them.
#      qbt -c     Prints addresses; host resolves them with the matching ELF.
#   2. A stripped ELF on the target:
#      qbt -c -f  Prints [?+0x0]; host resolves names with the pre-strip ELF.
#      qbt -c     Prints addresses; host resolves them in the same way.
#
# Usage:
#   ./qbt_test.sh  Or run make test-qbt in tests/ or the project root.
# Required environment:
#   TARGET_HOST  Target login, for example root@<target-ip>
#   TARGET_PASS  Login password
#
# First source qnxsdp-env.sh and run make deploy in qnx_backtrace/.
# Run make in tests/ to produce the host build/qmd_test_cxx ELF (repo-root build/).

set -u

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
REPO="$SCRIPT_DIR/../.."                          # Repository root
SYMBOLIZE="$REPO/qnx_backtrace/qbt_symbolize.py"
APP_SRC="$REPO/build/qmd_test_cxx"           # Unstripped ELF on the host
TARGET_HOST="${TARGET_HOST:?请先设置 TARGET_HOST, 例如: export TARGET_HOST=root@<target-ip>}"
TARGET_PASS="${TARGET_PASS:?请先设置 TARGET_PASS}"
# sshpass -e reads the password from SSHPASS
export SSHPASS="$TARGET_PASS"
QBT=/tmp/qbt
TDIR=/tmp/qbt_test
APP="$TDIR/qmd_test_cxx"                           # Test program on the target
# Expected functions, from the innermost frame to the outermost
EXPECTED="hold_inner(unsigned long) hold_middle(unsigned long) hold_outer() main _start"

SSH=(sshpass -e ssh -o StrictHostKeyChecking=no -o ConnectTimeout=10 "$TARGET_HOST")
SCP=(sshpass -e scp -o StrictHostKeyChecking=no)

pid=""
workdir=""

target() {
    "${SSH[@]}" "$@"
}

# Copy a file to the target, retrying a few times: an executable can stay busy for a
# moment after its process ended (ETXTBSY), and the SSH connection fails now and then
deploy_file() {
    local attempt
    for ((attempt = 0; attempt < 5; attempt++)); do
        "${SCP[@]}" "$1" "$TARGET_HOST:$2" && return 0
        sleep 1
    done
    return 1
}

fail() {
    echo "FAIL: $*" >&2
    exit 1
}

cleanup() {
    if [ -n "$pid" ]; then
        target "kill $pid 2>/dev/null" >/dev/null 2>&1
    fi
    target "rm -rf $TDIR" >/dev/null 2>&1
    [ -n "$workdir" ] && rm -rf "$workdir"
}
trap cleanup EXIT

# ------------------------------------------------------------------ Setup

[ -f "$SYMBOLIZE" ] || fail "找不到符号化脚本: $SYMBOLIZE"
[ -f "$APP_SRC" ] || fail "找不到 $APP_SRC, 请先在 tests/ 下执行 make"
[ -n "${QNX_HOST:-}" ] || fail "QNX_HOST 未设置, 先执行: source <QNX SDP 根目录>/qnxsdp-env.sh"
STRIP="$QNX_HOST/usr/bin/ntoaarch64-strip"
[ -x "$STRIP" ] || fail "找不到 $STRIP"
target "test -x $QBT" || fail "target 上没有 $QBT, 请先在 qnx_backtrace/ 下执行 make deploy"

workdir="$(mktemp -d)"
"$STRIP" -o "$workdir/qmd_test_cxx.stripped" "$APP_SRC" || fail "strip 失败"

target "mkdir -p $TDIR && rm -rf $TDIR/*"
deploy_file "$APP_SRC" "$APP" || fail "部署测试程序失败"

# Start the test program in hold mode and wait for the call chain
start_app() {
    # Keep cd on its own line: "cd ... && nohup ... &" backgrounds the whole subshell,
    # which keeps the SSH output channel open and prevents SSH from returning
    pid="$(target "cd $TDIR
                        nohup $APP hold >$TDIR/app.log 2>&1 </dev/null &
                        echo \$! > $TDIR/app.pid; sleep 1; cat $TDIR/app.pid")"
    [ -n "$pid" ] || fail "测试程序没有启动"
    target "grep -q holding $TDIR/app.log" || fail "测试程序没有进入 hold 模式"
}

stop_app() {
    # Wait after kill: overwriting an executable that is still running fails with ETXTBSY.
    # The file also stays busy for a moment after the process is gone, so wait until it
    # can be opened again
    target "kill $pid 2>/dev/null
           n=0; while kill -0 $pid 2>/dev/null && [ \$n -lt 20 ]; do
               sleep 0.1; n=\$((n + 1))
           done
           m=0; while [ \$m -lt 50 ] && ! : >> $APP 2>/dev/null; do
               sleep 0.1; m=\$((m + 1))
           done"
    pid=""
}

# Extract test-module functions from symbolized output, innermost first, and compare
check_chain() {     # $1: symbolized output file; $2: case name
    local got
    # Names are bracketed (qbt -f on target) or follow "-> " (host resolution);
    # remove the " [clone .isra.N]" suffix added by c++filt for GCC clones
    got="$(sed -n -E 's/.* qmd_test_cxx\+0x[0-9a-f]* \(map [0-9]+\) (.*)$/\1/p' "$1" \
           | sed -E 's/^\[//; s/\]$//; s/.*-> //; s/ \[clone .*//; s/\+0x[0-9a-f]*$//' \
           | tr '\n' ' ' | sed 's/ $//')"
    echo "  解析出的调用链 (最内层在前): $got"
    [ "$got" = "$EXPECTED" ] || fail "$2: 调用链与期望不符, 期望: $EXPECTED"
}

# Capture one target backtrace: $1 = qbt arguments; $2 = output file prefix
capture() {
    local out="$workdir/$2.txt"

    target "$QBT -p $pid -c $1" >"$out.raw.txt" 2>&1
    echo
    echo "==== [$CASE] target 上: qbt -p $pid -c $1 ===="
    grep -v '^# map' "$out.raw.txt"
    grep -q 'qmd_test_cxx+0x' "$out.raw.txt" || fail "$CASE: qbt 输出里没有测试程序的栈帧"
    target "kill -0 $pid" || fail "$CASE: qbt 抓取后测试进程已退出"
}

# Resolve on the host and check: $1 controls whether --lib is passed
symbolize_and_check() {
    local out="$workdir/$CASE.sym.txt"

    # shellcheck disable=SC2086
    python3 "$SYMBOLIZE" ${1:+--lib "$REPO/build"} \
        "$workdir/$CASE.txt.raw.txt" >"$out" 2>"$out.err"
    echo "==== [$CASE] host 侧符号化 ===="
    sed 's/  elf=.*//' "$out" | grep -v '^# map'
    [ -s "$out.err" ] && cat "$out.err"
    check_chain "$out" "$CASE"
}

# --------------------------------------------------- Case 1: unstripped ELF

CASE=unstripped-f
echo "#### 用例 1a: 未 strip 的 ELF, qbt -f 在 target 上打印函数名"
start_app
capture "-f" "$CASE"
grep 'qmd_test_cxx+0x' "$workdir/$CASE.txt.raw.txt" | grep -q '\[_Z' \
    || fail "$CASE: target 上没有打印出测试程序的函数名"
grep 'qmd_test_cxx+0x' "$workdir/$CASE.txt.raw.txt" | grep -q '\[?+0x0\]' \
    && fail "$CASE: 未 strip 的 ELF 在 target 上应能解析函数名, 却出现了 [?+0x0]"
symbolize_and_check ""
stop_app

CASE=unstripped
echo
echo "#### 用例 1b: 未 strip 的 ELF, qbt 只输出地址, host 侧解析"
start_app
capture "" "$CASE"
grep 'qmd_test_cxx+0x' "$workdir/$CASE.txt.raw.txt" | grep -q '\[_Z' \
    && fail "$CASE: 不带 -f 时 target 上不应打印函数名"
symbolize_and_check yes
stop_app

# ----------------------------------------------------- Case 2: stripped ELF

deploy_file "$workdir/qmd_test_cxx.stripped" "$APP" \
    || fail "部署 strip 后的测试程序失败"

CASE=stripped-f
echo
echo "#### 用例 2a: strip 后的 ELF, target 上打印 [?+0x0], host 侧用 strip 前的 ELF 解析"
start_app
capture "-f" "$CASE"
grep 'qmd_test_cxx+0x' "$workdir/$CASE.txt.raw.txt" | grep -q '\[?+0x0\]' \
    || fail "$CASE: strip 后 target 上应打印 [?+0x0]"
symbolize_and_check yes
grep -q 'BUILDID 不匹配' "$workdir/$CASE.sym.txt.err" \
    && fail "$CASE: strip 前后 BuildID 不一致, 请重新执行 make"
stop_app

CASE=stripped
echo
echo "#### 用例 2b: strip 后的 ELF, qbt 只输出地址, host 侧用 strip 前的 ELF 解析"
start_app
capture "" "$CASE"
symbolize_and_check yes
stop_app

echo
echo "PASS: 4 个用例全部通过, 调用链均为: $EXPECTED"
