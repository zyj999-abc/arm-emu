#!/usr/bin/env bash
# arm-emu 干净 checkout 复现/验收入口（M7 / TD-05）
# 用法：make audit   或   tools/acceptance.sh
# 作用：依次执行 make check 与 make boottest，汇总各项 RC、关键日志名与关键行。
# build/Image 是外部资产（.gitignore）：仓库当前无下载脚本/镜像源，缺失时
# boottest 会显式记录 SKIP 并跳过 --parse-only 阶段，不静默失败。
set -u

ROOT=$(cd "$(dirname "$0")/.." && pwd)
cd "$ROOT" || { echo "无法定位项目根目录"; exit 1; }
mkdir -p build

CHECK_LOG=build/acceptance-check.log
BOOT_LOG=build/acceptance-boot.log

echo "== arm-emu acceptance =="
echo "项目根目录: $ROOT"
echo

if [ -f build/Image ]; then
    echo "[image] build/Image 存在：执行真实 Image 头解析阶段"
else
    echo "[image] build/Image 缺失：无既有下载脚本/镜像源，跳过 --parse-only 阶段（显式记录）"
fi
echo

make check >"$CHECK_LOG" 2>&1
RC_CHECK=$?
make boottest >"$BOOT_LOG" 2>&1
RC_BOOT=$?

echo "[check]    RC=$RC_CHECK  log=$CHECK_LOG"
grep -E "failures = |passed|encodings match|\[memguard\] failures" "$CHECK_LOG" | sed 's/^/           /'
echo
echo "[boottest] RC=$RC_BOOT  log=$BOOT_LOG （阶段日志 build/boottest.log）"
grep -E "BOOTTEST PASS|PARSE-ONLY PASS|SKIP:|FAIL:" "$BOOT_LOG" | sed 's/^/           /'
echo

if [ "$RC_CHECK" -eq 0 ] && [ "$RC_BOOT" -eq 0 ]; then
    echo "AUDIT OK: check 与 boottest 均 RC=0"
    exit 0
fi
echo "AUDIT FAIL: RC_CHECK=$RC_CHECK RC_BOOT=$RC_BOOT"
exit 1
