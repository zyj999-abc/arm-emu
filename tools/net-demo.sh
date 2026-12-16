#!/bin/sh
# 波10 virtio-net 可复现验收：真实 Linux 6.1 内核 + virtio_net + 宿主 UDP/TCP echo
#
# 前置：build/Image（Debian arm64 6.1）、tools/kernel-db 模块包、clang、python3。
# 产物：build/rootfs-net.cpio.gz、build/init-net.elf、
#       build/w10-boot-net.log（串口+摘要）、build/w10-udp.log / w10-http.log（宿主侧计数）。
#
# guest 侧证据（串口）：
#   W10-NET: UDP: recv n=25        —— 经 10.0.2.2:9999 NAT 到宿主 127.0.0.1 echo 往返
#   TCP: connect 10.0.2.2:8080 OK / TCP: recv n=132 —— HTTP 响应全文
set -e
ROOT=$(cd "$(dirname "$0")/.." && pwd)
cd "$ROOT"
BUILD="$ROOT/build"
MODS=tools/kernel-db/pkg/lib/modules/6.1.0-50-arm64/kernel
OUT="${OUT:-$BUILD/w10-boot-net.log}"

[ -f "$BUILD/libarmemu.so" ] || make "$BUILD/libarmemu.so"

if [ ! -f "$BUILD/init-net.elf" ]; then
    clang --target=aarch64-linux-gnu -c tools/init-net.S -o "$BUILD/init-net.o"
    python3 tools/mkinitelf.py "$BUILD/init-net.o" "$BUILD/init-net.elf"
fi

# Debian virtio_net.ko 带签名，而本内核 keyring 无对应 key（ENOKEY）。
# 去掉追加签名（MODULE_SIG_FORCE=n，未签名模块可加载），仅在实验根文件系统中使用。
python3 - "$MODS/drivers/net/virtio_net.ko" "$BUILD/w10-virtio_net-nosig.ko" <<'PY'
import sys
d = open(sys.argv[1], 'rb').read()
shoff = int.from_bytes(d[0x28:0x30], 'little')
entsz, n = int.from_bytes(d[0x3a:0x3c], 'little'), int.from_bytes(d[0x3c:0x3e], 'little')
open(sys.argv[2], 'wb').write(d[:shoff + entsz * n])
PY

python3 tools/mkrootfs.py \
    --busybox build/l4/rootfs/usr/bin/busybox \
    --init tools/init-l4-net2.sh \
    -o "$BUILD/rootfs-net.cpio.gz" \
    --dir /lib --dir /lib/modules \
    --extra /lib/modules/virtio_mmio.ko="$MODS/drivers/virtio/virtio_mmio.ko" \
    --extra /lib/modules/failover.ko="$MODS/net/core/failover.ko" \
    --extra /lib/modules/net_failover.ko="$MODS/drivers/net/net_failover.ko" \
    --extra /lib/modules/virtio_net.ko="$BUILD/w10-virtio_net-nosig.ko" \
    --extra /init-net="$BUILD/init-net.elf"

rm -f "$BUILD/w10-udp.log" "$BUILD/w10-http.log"
python3 tools/host_http_echo.py & HTTP_PID=$!
python3 tools/host_udp_echo.py & UDP_PID=$!
trap 'kill $HTTP_PID $UDP_PID 2>/dev/null || true' EXIT
sleep 0.3

timeout 900 python3 tools/boot_run.py --jit 0 --max 1250000000 \
    --initrd "$BUILD/rootfs-net.cpio.gz" --out "$OUT"
rc=$?
echo "net-demo: boot_rc=$rc log=$OUT"
grep -aE "UDP: recv|TCP: connect|TCP: recv|W10-NET: done" "$OUT" || true
exit $rc
