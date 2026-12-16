#!/bin/sh
# L4-NET 真实内核验收入口：加载 virtio 模块、配置 eth0，然后 exec 裸 syscall
# 网络测试程序 /init-net（tools/init-net.S 编译产物）。
# 说明：busybox 的 sleep/ping/wget applet 会命中模拟器 FP/SIMD 覆盖缺口，
# 因此数据面验证交给不依赖这些编码的自研汇编程序。
exec 1>&0 2>&0
echo "L4-NET2: init start (pid $$)"
/bin/busybox insmod /lib/modules/virtio_mmio.ko;  echo "L4-NET2: mmio rc=$?"
/bin/busybox insmod /lib/modules/failover.ko;     echo "L4-NET2: failover rc=$?"
/bin/busybox insmod /lib/modules/net_failover.ko; echo "L4-NET2: net_failover rc=$?"
/bin/busybox insmod /lib/modules/virtio_net.ko;   echo "L4-NET2: virtio_net rc=$?"
/bin/busybox ifconfig lo up
/bin/busybox ifconfig eth0 10.0.2.15 netmask 255.255.255.0 up
/bin/busybox route add default gw 10.0.2.2
/bin/busybox ifconfig eth0
echo "L4-NET2: configured, exec /init-net"
exec /init-net
