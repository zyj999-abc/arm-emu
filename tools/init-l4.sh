#!/bin/sh
# L4.2 真实用户态 init：Debian arm64 busybox（静态 ELF）
# 验收目标：脚本 shebang（binfmt_script）→ busybox 真实 ELF → fork 多进程 → 串口
# r29 教训：6.1 内核只给 init 开 fd0；r33 实测：新开 /dev/console（open）
# 会阻塞在 tty open（等待载波），改用 fd 复制复用内核已开的 console
exec 1>&0 2>&0
echo "L4-REAL-USERLAND: busybox init started on arm-emu (pid $$)"
/bin/busybox uname -m
/bin/busybox echo "L4-REAL-USERLAND: uname via busybox applet OK"
# 多进程实证：fork 子进程，父子各写一行
/bin/busybox sh -c 'echo "L4-REAL-USERLAND: child process alive, pid=$$"'
/bin/busybox echo "L4-REAL-USERLAND: parent (pid=$$) waited for child, rc=$?"
/bin/busybox ps
echo "L4-REAL-USERLAND: /init is running on arm-emu (real Debian arm64 userland)!"
