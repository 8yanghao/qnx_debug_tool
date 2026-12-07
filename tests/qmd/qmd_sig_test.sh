#!/usr/bin/env bash
# qmd_sig_test.sh — 验证 qmd 的 SIGUSR2 信号触发的泄漏报告
#
# 在 target 上后台启动 qmd_test_cxx 的循环泄漏模式 (默认每 5 秒泄漏一笔),
# 连续发送 DUMPS 次 SIGUSR2, 每次取回报告并检查, 最后打印符号化后的泄漏信息。
#
# 检查项:
#   1. 每次发信号后报告被重新写出, trigger 为 signal
#   2. 测试程序的 stderr 打印了对应的 qmd 汇总行
#   3. 报告中的泄漏条数逐次增加 (循环泄漏在累积)
#   4. 发信号后测试进程仍在运行
#   5. 符号化后的聚合结果里有循环泄漏的分配点 loop_leak()
#
# 用法:
#   ./qmd_sig_test.sh [间隔秒数]     默认 5 (也可在 tests/ 或项目根目录下执行 make test-signal)
# 环境变量:
#   TARGET_HOST  target 登录地址, 例如 root@<target-ip> (必填)
#   TARGET_PASS  登录密码 (必填)
#   DUMPS        发送信号的次数 (默认 3)
#
# 运行前先在 qmd/ 下执行 make deploy, 再在 tests/ 下执行 make deploy。
# 符号化时要按 BuildID 对上, 所以 target 上的 qmd_test_cxx 要和 host 上
# tests/build/qmd_test_cxx 是同一次编译的产物。

set -u

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
REPO="$SCRIPT_DIR/../.."                          # 项目根目录
SYMBOLIZE="$REPO/qnx_backtrace/qbt_symbolize.py"
APP_ELF="$REPO/tests/build/qmd_test_cxx"          # host 上未 strip 的 ELF
TARGET_HOST="${TARGET_HOST:?请先设置 TARGET_HOST, 例如: export TARGET_HOST=root@<target-ip>}"
TARGET_PASS="${TARGET_PASS:?请先设置 TARGET_PASS}"
# sshpass -e 从环境变量 SSHPASS 读密码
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

# ------------------------------------------------------------------ 启动

case "$INTERVAL" in
    ''|*[!0-9]*) fail "间隔必须是正整数秒, 得到: $INTERVAL" ;;
esac
[ "$INTERVAL" -gt 0 ] || fail "间隔必须是正整数秒, 得到: $INTERVAL"
[ -f "$SYMBOLIZE" ] || fail "找不到符号化脚本: $SYMBOLIZE"

target "test -f $BIN_DIR/libqmd.so && test -x $BIN_DIR/qmd_test_cxx" \
    || fail "target 上没有 $BIN_DIR/libqmd.so 或 qmd_test_cxx, 请先在 qmd/ 下执行 make deploy"

workdir="$(mktemp -d)"

# nohup: ssh 会话结束后进程继续运行; LD_PRELOAD 只作用于测试程序本身
pid="$(target "cd $BIN_DIR && rm -f $BIN_DIR/qmd.*.txt $LOG $PIDFILE
         QMD_OPTIONS=leak_track,backtrace=16 LD_PRELOAD=$BIN_DIR/libqmd.so \
             nohup $BIN_DIR/qmd_test_cxx loop $INTERVAL >$LOG 2>&1 &
         echo \$! > $PIDFILE; sleep 1; cat $PIDFILE")"
[ -n "$pid" ] || fail "测试程序没有启动"

report="$BIN_DIR/qmd.$pid.txt"
echo "测试程序已启动: pid $pid, 每 ${INTERVAL}s 泄漏一笔"

# ------------------------------------------------------------------ 发信号并检查

leaks=0
prev_leaks=0
for i in $(seq 1 "$DUMPS"); do
    # 报告延迟到下一次分配时写出, 所以最多等 (间隔 + 5) 秒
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
    # waited / signal_dumps / stderr_lines / alive 由上面的 eval 赋值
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

# ------------------------------------------------------------ 打印泄漏信息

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
