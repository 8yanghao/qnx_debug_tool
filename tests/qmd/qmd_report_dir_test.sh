#!/usr/bin/env bash
# qmd_report_dir_test.sh — Verify the directory qmd writes its leak report to
#
# qmd_test exits at once, so every run produces one report (the atexit dump).
# The path is taken from the summary line qmd prints on stderr and checked
# against the directory expected for the environment of that run.
#
# Checks:
#   1. No setting: the report is /tmp/qmd.<pid>.txt.
#   2. QMD_REPORT_DIR=<dir>: the report is <dir>/qmd.<pid>.txt.
#   3. QMD_REPORT_DIR=<dir that cannot be used>: the report goes to /var/qmd.<pid>.txt
#      and stderr names both directories.
#   4. QMD_DUMP_FILE still names the report exactly, even together with QMD_REPORT_DIR.
#
# Usage:
#   ./qmd_report_dir_test.sh    or run make test-report-dir
# Environment:
#   TARGET_HOST  Target login, for example root@<target-ip> (required)
#   TARGET_PASS  Login password (required)
#
# First deploy libqmd.so (make -C qmd deploy-bin) and the test programs
# (make -C tests deploy).

set -u -o pipefail

TARGET_HOST="${TARGET_HOST:?请先设置 TARGET_HOST, 例如: export TARGET_HOST=root@<target-ip>}"
TARGET_PASS="${TARGET_PASS:?请先设置 TARGET_PASS}"
# sshpass -e reads the password from SSHPASS
export SSHPASS="$TARGET_PASS"

BIN_DIR=/tmp
FALLBACK_DIR=/var
REPORT_DIR="$BIN_DIR/qmd_report_dir"
MISSING_DIR="$BIN_DIR/qmd_missing_dir/sub"
DUMP_FILE="$BIN_DIR/qmd_report_one.txt"
QMD_OPTIONS=leak_track,backtrace=4

SSH=(sshpass -e ssh -o StrictHostKeyChecking=no -o ConnectTimeout=10 "$TARGET_HOST")

target() {
    "${SSH[@]}" "$@"
}

fail() {
    echo "FAIL: $*" >&2
    exit 1
}

cleanup() {
    target "rm -f $BIN_DIR/qmd.*.txt $FALLBACK_DIR/qmd.*.txt $DUMP_FILE; \
             rmdir $REPORT_DIR 2>/dev/null" >/dev/null 2>&1
}
trap cleanup EXIT

target "test -f $BIN_DIR/libqmd.so && test -x $BIN_DIR/qmd_test" \
    || fail "target 上没有 $BIN_DIR/libqmd.so 或 qmd_test, 请先执行 make deploy"
target "mkdir -p $REPORT_DIR && rm -f $REPORT_DIR/* $DUMP_FILE" || fail "无法准备测试目录"

# run_case <name> <expected path (may contain * for the pid)> <environment assignments...>
# Leaves the program's output in case_output and fails unless qmd reports a path
# matching the expected one and that file exists on the target.
run_case() {
    local name="$1" expected="$2"
    shift 2
    local output path
    output="$(target "cd $BIN_DIR && env QMD_OPTIONS=$QMD_OPTIONS $* LD_PRELOAD=$BIN_DIR/libqmd.so ./qmd_test 2>&1")"
    path="$(sed -n 's/^qmd: [0-9][0-9]* leaks, [0-9][0-9]* bytes -> \(.*\) (exit)$/\1/p' <<<"$output")"
    [ -n "$path" ] || fail "$name: 程序没有输出报告路径: $output"
    # shellcheck disable=SC2053  # the expected path holds * in place of the pid
    [[ "$path" == $expected ]] || fail "$name: 报告写到了 $path, 应为 $expected"
    target "test -s $path" || fail "$name: target 上没有报告文件 $path"
    case_output="$output"
}

echo "#### 用例 1: 不设置时写到 $BIN_DIR"
run_case "默认目录" "$BIN_DIR/qmd.*.txt"
grep '^qmd:' <<<"$case_output"

echo "#### 用例 2: QMD_REPORT_DIR=$REPORT_DIR"
run_case "QMD_REPORT_DIR" "$REPORT_DIR/qmd.*.txt" QMD_REPORT_DIR="$REPORT_DIR"
grep '^qmd:' <<<"$case_output"

echo "#### 用例 3: QMD_REPORT_DIR 指向无法使用的目录, 切换到 $FALLBACK_DIR"
run_case "回退目录" "$FALLBACK_DIR/qmd.*.txt" QMD_REPORT_DIR="$MISSING_DIR"
output="$case_output"
echo "$output"
echo "$output" | grep -q "cannot open $MISSING_DIR/qmd\..*using $FALLBACK_DIR/" \
    || fail "回退目录: stderr 没有说明从 $MISSING_DIR 切换到了 $FALLBACK_DIR"
target "test -e $MISSING_DIR" && fail "回退目录: qmd 不应创建 $MISSING_DIR"

echo "#### 用例 4: QMD_DUMP_FILE 指定完整的报告路径"
run_case "QMD_DUMP_FILE" "$DUMP_FILE" QMD_DUMP_FILE="$DUMP_FILE" QMD_REPORT_DIR="$REPORT_DIR"
grep '^qmd:' <<<"$case_output"

echo "PASS: 报告目录的 4 个用例全部通过"
