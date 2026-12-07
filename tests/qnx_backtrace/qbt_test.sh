#!/usr/bin/env bash
# qbt_test.sh — 用 C++ 测试程序验证 qbt 的线程回溯和 host 侧符号化
#
# 测试目标是 qmd_test_cxx 的 hold 模式: 进程停在固定的调用链里
#     _start <- main <- hold_outer() <- hold_middle() <- hold_inner()
# 直到被 kill。qbt 在任意时刻抓到的调用栈都应当是这 5 帧。
#
# 用例:
#   1. 未 strip 的 ELF 在 target 上
#      qbt -c -f  target 上直接打印函数名, host 侧符号化脚本原样保留并还原 C++ 名字
#      qbt -c     target 上只打印地址, host 侧用 host 上的 ELF 解析
#   2. strip 后的 ELF 在 target 上
#      qbt -c -f  target 上这些帧打印 [?+0x0], 导出后用 strip 前的 ELF 解析出函数名
#      qbt -c     同上, 只打印地址, host 侧解析
#
# 用法:
#   ./qbt_test.sh            (也可在 tests/ 或项目根目录下执行 make test-qbt)
# 环境变量 (必填):
#   TARGET_HOST  target 登录地址, 例如 root@<target-ip>
#   TARGET_PASS  登录密码
#
# 运行前: source qnxsdp-env.sh, 在 qnx_backtrace/ 下执行过 make deploy,
#         在 tests/ 下执行过 make (生成 host 上的 build/qmd_test_cxx)。

set -u

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
REPO="$SCRIPT_DIR/../.."                          # 项目根目录
SYMBOLIZE="$REPO/qnx_backtrace/qbt_symbolize.py"
APP_SRC="$REPO/tests/build/qmd_test_cxx"           # host 上未 strip 的 ELF
TARGET_HOST="${TARGET_HOST:?请先设置 TARGET_HOST, 例如: export TARGET_HOST=root@<target-ip>}"
TARGET_PASS="${TARGET_PASS:?请先设置 TARGET_PASS}"
# sshpass -e 从环境变量 SSHPASS 读密码
export SSHPASS="$TARGET_PASS"
QBT=/tmp/qbt
TDIR=/tmp/qbt_test
APP="$TDIR/qmd_test_cxx"                           # target 上的测试程序
# 调用栈从最内层到最外层应当出现的函数
EXPECTED="hold_inner(unsigned long) hold_middle(unsigned long) hold_outer() main _start"

SSH=(sshpass -e ssh -o StrictHostKeyChecking=no -o ConnectTimeout=10 "$TARGET_HOST")
SCP=(sshpass -e scp -o StrictHostKeyChecking=no)

pid=""
workdir=""

target() {
    "${SSH[@]}" "$@"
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

# ------------------------------------------------------------------ 准备

[ -f "$SYMBOLIZE" ] || fail "找不到符号化脚本: $SYMBOLIZE"
[ -f "$APP_SRC" ] || fail "找不到 $APP_SRC, 请先在 tests/ 下执行 make"
[ -n "${QNX_HOST:-}" ] || fail "QNX_HOST 未设置, 先执行: source <QNX SDP 根目录>/qnxsdp-env.sh"
STRIP="$QNX_HOST/usr/bin/ntoaarch64-strip"
[ -x "$STRIP" ] || fail "找不到 $STRIP"
target "test -x $QBT" || fail "target 上没有 $QBT, 请先在 qnx_backtrace/ 下执行 make deploy"

workdir="$(mktemp -d)"
"$STRIP" -o "$workdir/qmd_test_cxx.stripped" "$APP_SRC" || fail "strip 失败"

target "mkdir -p $TDIR && rm -rf $TDIR/*"
"${SCP[@]}" "$APP_SRC" "$TARGET_HOST:$APP" || fail "部署测试程序失败"

# 启动 hold 模式的测试程序, 等它进入调用链
start_app() {
    # cd 单独一行: 若写成 "cd ... && nohup ... &", 后台运行的是整个子 shell,
    # 它会一直占着 ssh 的输出通道, 导致 ssh 不返回
    pid="$(target "cd $TDIR
                        nohup $APP hold >$TDIR/app.log 2>&1 </dev/null &
                        echo \$! > $TDIR/app.pid; sleep 1; cat $TDIR/app.pid")"
    [ -n "$pid" ] || fail "测试程序没有启动"
    target "grep -q holding $TDIR/app.log" || fail "测试程序没有进入 hold 模式"
}

stop_app() {
    # kill 之后等进程真正退出: 进程还在时覆盖它的可执行文件会失败 (ETXTBSY)
    target "kill $pid 2>/dev/null
           n=0; while kill -0 $pid 2>/dev/null && [ \$n -lt 20 ]; do
               sleep 0.1; n=\$((n + 1))
           done"
    pid=""
}

# 从符号化输出中取出测试程序模块里的函数名 (最内层在前), 与期望的调用链比较
check_chain() {     # $1: 符号化输出文件, $2: 用例名
    local got
    # 函数名在方括号里 (qbt -f 在 target 上解析的) 或在 "-> " 之后 (host 侧解析的);
    # c++filt 会在 GCC 克隆函数的名字后面加上 " [clone .isra.N]", 比较时去掉
    got="$(sed -n -E 's/.* qmd_test_cxx\+0x[0-9a-f]* \(map [0-9]+\) (.*)$/\1/p' "$1" \
           | sed -E 's/^\[//; s/\]$//; s/.*-> //; s/ \[clone .*//; s/\+0x[0-9a-f]*$//' \
           | tr '\n' ' ' | sed 's/ $//')"
    echo "  解析出的调用链 (最内层在前): $got"
    [ "$got" = "$EXPECTED" ] || fail "$2: 调用链与期望不符, 期望: $EXPECTED"
}

# 在 target 上抓一次回溯: $1 = qbt 参数, $2 = 输出文件名前缀
capture() {
    local out="$workdir/$2.txt"

    target "$QBT -p $pid -c $1" >"$out.raw.txt" 2>&1
    echo
    echo "==== [$CASE] target 上: qbt -p $pid -c $1 ===="
    grep -v '^# map' "$out.raw.txt"
    grep -q 'qmd_test_cxx+0x' "$out.raw.txt" || fail "$CASE: qbt 输出里没有测试程序的栈帧"
    target "kill -0 $pid" || fail "$CASE: qbt 抓取后测试进程已退出"
}

# 用 host 侧的 ELF 解析并检查: $1 = 是否给符号化脚本传 --lib
symbolize_and_check() {
    local out="$workdir/$CASE.sym.txt"

    # shellcheck disable=SC2086
    python3 "$SYMBOLIZE" ${1:+--lib "qmd_test_cxx=$APP_SRC"} \
        "$workdir/$CASE.txt.raw.txt" >"$out" 2>"$out.err"
    echo "==== [$CASE] host 侧符号化 ===="
    sed 's/  elf=.*//' "$out" | grep -v '^# map'
    [ -s "$out.err" ] && cat "$out.err"
    check_chain "$out" "$CASE"
}

# ------------------------------------------------- 用例 1: 未 strip 的 ELF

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

# ---------------------------------------------------- 用例 2: strip 后的 ELF

"${SCP[@]}" "$workdir/qmd_test_cxx.stripped" "$TARGET_HOST:$APP" || fail "部署 strip 后的测试程序失败"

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
