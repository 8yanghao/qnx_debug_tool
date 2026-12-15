#!/usr/bin/env bash
# qmd_sig_test.sh — Verify qmd leak reports triggered by SIGUSR2
#
# Start qmd_test_cxx in leak-loop mode on the target (one leak every 5 seconds
# by default). Send SIGUSR2 DUMPS times, retrieve and check each report, then
# print the symbolized leak information.
#
# Checks:
#   1. Each signal rewrites the report with trigger set to signal.
#   2. The test program writes the corresponding qmd summary to stderr.
#   3. Leak counts increase as the loop accumulates allocations.
#   4. The test process remains alive after each signal.
#   5. Symbolized aggregation includes the loop_leak() allocation site.
#
# Usage:
#   ./qmd_sig_test.sh [interval-seconds]  Default: 5; or run make test-signal.
# Environment:
#   TARGET_HOST  Target login, for example root@<target-ip> (required)
#   TARGET_PASS  Login password (required)
#   DUMPS        Number of signals to send (default: 3)
#
# First run make deploy in qmd/, then make deploy in tests/.
# Symbolization requires matching BuildIDs: the target qmd_test_cxx and the
# host tests/build/qmd_test_cxx must come from the same build.

set -u

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
REPO="$SCRIPT_DIR/../.."                          # Repository root
SYMBOLIZE="$REPO/qnx_backtrace/qbt_symbolize.py"
APP_ELF="$REPO/tests/build/qmd_test_cxx"          # Unstripped ELF on the host
TARGET_HOST="${TARGET_HOST:?请先设置 TARGET_HOST, 例如: export TARGET_HOST=root@<target-ip>}"
TARGET_PASS="${TARGET_PASS:?请先设置 TARGET_PASS}"
# sshpass -e reads the password from SSHPASS
export SSHPASS="$TARGET_PASS"
BIN_DIR=/tmp
INTERVAL="${1:-5}"
DUMPS="${DUMPS:-3}"

SSH=(sshpass -e ssh -o StrictHostKeyChecking=no -o ConnectTimeout=10 "$TARGET_HOST")
SCP=(sshpass -e scp -o StrictHostKeyChecking=no)

LOG="$BIN_DIR/qmd_sig_test.log"
PIDFILE="$BIN_DIR/qmd_sig_test.pid"
pid=""

target() {
    "${SSH[@]}" "$@"
}

fail() {
    echo "FAIL: $*" >&2
    exit 1
}

cleanup() {
    if [ -n "$pid" ]; then
        target "kill $pid 2>/dev/null; rm -f $BIN_DIR/qmd.$pid.txt $LOG $PIDFILE" \
            >/dev/null 2>&1
    fi
    [ -n "${workdir:-}" ] && rm -rf "$workdir"
}
trap cleanup EXIT

# ------------------------------------------------------------------ Start

case "$INTERVAL" in
    ''|*[!0-9]*) fail "间隔必须是正整数秒, 得到: $INTERVAL" ;;
esac
[ "$INTERVAL" -gt 0 ] || fail "间隔必须是正整数秒, 得到: $INTERVAL"
[ -f "$SYMBOLIZE" ] || fail "找不到符号化脚本: $SYMBOLIZE"

target "test -f $BIN_DIR/libqmd.so && test -x $BIN_DIR/qmd_test_cxx" \
    || fail "target 上没有 $BIN_DIR/libqmd.so 或 qmd_test_cxx, 请先在 qmd/ 下执行 make deploy"

workdir="$(mktemp -d)"

# nohup survives SSH disconnects; LD_PRELOAD applies only to the test program
pid="$(target "cd $BIN_DIR && rm -f $BIN_DIR/qmd.*.txt $LOG $PIDFILE
         QMD_OPTIONS=leak_track,backtrace=16 LD_PRELOAD=$BIN_DIR/libqmd.so \
             nohup $BIN_DIR/qmd_test_cxx loop $INTERVAL >$LOG 2>&1 &
         echo \$! > $PIDFILE; sleep 1; cat $PIDFILE")"
[ -n "$pid" ] || fail "测试程序没有启动"

report="$BIN_DIR/qmd.$pid.txt"
echo "测试程序已启动: pid $pid, 每 ${INTERVAL}s 泄漏一笔"

# --------------------------------------------------------- Signal and check

leaks=0
prev_leaks=0
for i in $(seq 1 "$DUMPS"); do
    # Reports wait for the next allocation; allow up to (interval + 5) seconds
    limit=$((INTERVAL + 5))
    result="$(target "before=\$(grep '^# stats' $report 2>/dev/null)
              kill -USR2 $pid && waited=0
              while [ \$waited -lt $limit ]; do
                  sleep 1; waited=\$((waited + 1))
                  now=\$(grep '^# stats' $report 2>/dev/null)
                  [ -n \"\$now\" ] && [ \"\$now\" != \"\$before\" ] && break
              done
              echo \"waited=\$waited\"
              grep -c 'trigger signal' $report 2>/dev/null | sed 's/^/signal_dumps=/'
              grep -c '^--- leak' $report 2>/dev/null | sed 's/^/leaks=/'
              grep -c '^qmd: .*(signal)\$' $LOG 2>/dev/null | sed 's/^/stderr_lines=/'
              kill -0 $pid 2>/dev/null && echo alive=1 || echo alive=0")"

    eval "$result"
    # The eval above sets waited, signal_dumps, stderr_lines and alive
    # shellcheck disable=SC2154
    echo "第 $i 次信号: ${waited}s 后报告写出, 泄漏 $leaks 条"

    [ "$waited" -lt "$limit" ] || fail "第 $i 次发信号后 ${limit}s 内报告没有被重新写出"
    [ "${signal_dumps:-0}" -ge 1 ] || fail "报告的 trigger 不是 signal"
    [ "${stderr_lines:-0}" -eq "$i" ] || fail "测试程序 stderr 上的 qmd 汇总行数为 $stderr_lines, 应为 $i"
    [ "$leaks" -gt "$prev_leaks" ] || fail "泄漏条数没有增加: 上次 ${prev_leaks:-0}, 本次 $leaks"
    [ "${alive:-0}" -eq 1 ] || fail "发送信号后测试进程已退出"
    prev_leaks="$leaks"
done

"${SCP[@]}" "$TARGET_HOST:$report" "$workdir/qmd_report.txt" || fail "取回报告失败"

# --------------------------------------------------- Print leak information

lib_args=()
if [ -f "$APP_ELF" ]; then
    lib_args=(--lib "qmd_test_cxx=$APP_ELF")
else
    echo "注意: host 上没有 tests/build/qmd_test_cxx, 报告中的测试程序帧只显示地址" >&2
fi

echo
echo "==== 测试程序 stderr ===="
"${SCP[@]}" "$TARGET_HOST:$LOG" "$workdir/qmd_stderr.log" >/dev/null 2>&1
grep '^qmd:' "$workdir/qmd_stderr.log"

echo
echo "==== 最后一份报告的泄漏聚合 (host 侧符号化) ===="
symbolized="$(python3 "$SYMBOLIZE" --leaks "${lib_args[@]}" "$workdir/qmd_report.txt" 2>/dev/null)"
echo "$symbolized"
echo "$symbolized" | grep -q 'loop_leak' || fail "聚合结果里没有循环泄漏的分配点 loop_leak()"

echo "PASS: SIGUSR2 触发的泄漏报告验证通过 ($DUMPS 次信号, 最后一份报告 $leaks 条泄漏)"
