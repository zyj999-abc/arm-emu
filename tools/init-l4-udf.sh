#!/bin/sh
# L4A-02 真实用户态验收：busybox init + 子进程执行 udf #0，观察 SIGILL。
# 由 tools/mkrootfs.py --init 打包；与 init-l4.sh 的差异仅在末尾追加：
#   /undef_test           执行未定义指令（模拟器应注入 EL1 → Linux SIGILL）
#   echo rc=$?            外壳报 132 = 128+SIGILL 即内核收到异常并投递信号
exec 1>&0 2>&0
echo "L4-REAL-USERLAND: busybox init started on arm-emu (pid $$)"
/bin/busybox uname -m
/bin/busybox echo "L4-REAL-USERLAND: uname via busybox applet OK"
/bin/busybox sh -c 'echo "L4-REAL-USERLAND: child process alive, pid=$$"'
/bin/busybox echo "L4-REAL-USERLAND: parent (pid=$$) waited for child, rc=$?"
/bin/busybox ps
echo "L4-REAL-USERLAND: /init is running on arm-emu (real Debian arm64 userland)!"
# L4A-02 核心验收：子进程执行未定义指令
/undef_test
echo "WAVE4A-UDF: shell observed exit status rc=$? (132 = 128 + SIGILL)"
