// branch_ret：回归用例——向后 b 不得置位 x30（B=000101，BL=100101，区分位 bit31）。
// 结构：bl 子例程内含向后 b 循环；若 b 被误判为 BL，x30 会被改写，
// 子例程返回后 ret 将跳回错误地址导致死循环/错误输出。
.org 0x1000
movz x9, #0          // 失败标记
bl sub1              // 调用子例程
cmp x1, #3           // 子例程循环 3 次后 x1==3
b.ne bad
cmp x9, #0
b.ne bad
movz x0, #4
movz x1, #0x2000
svc #0
b fin
bad:
movz x0, #4
movz x1, #0x2010
svc #0
fin:
movz x0, #0x18
svc #0

sub1:
movz x1, #0
l1:
add x1, x1, #1       // 向后 b 的回归：x30 在此不得被改写
cmp x1, #3
b.ne l1              // 向后条件分支
ret
.org 0x2000
.asciz "BBL OK"
.org 0x2010
.asciz "BBL BAD"
