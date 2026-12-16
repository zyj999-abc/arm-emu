#!/usr/bin/env bash
# make_android_boot.sh — 由 ACK 内核 + ramdisk + DTB 组装 Android 14 引导三件套
#
# 用法:
#   tools/android/make_android_boot.sh <kernel-Image> <ramdisk> <dtb> <outdir>
#       kernel-Image  ARM64 Image（可含 EFI stub；本仓库实测 ACK 内核即为此形态）
#       ramdisk       gzip(cpío) / lz4-legacy(cpio) / 裸 cpio 均可
#       dtb           机器 FDT（如 build/board.dtb）
#       outdir        输出目录，生成 boot.img / init_boot.img / vendor_boot.img
#
# 产物布局（Android 13+/GKI）：
#   boot.img        = boot header v4 + GKI 内核（ramdisk_size=0）
#   init_boot.img   = init_boot header v4 + generic ramdisk
#   vendor_boot.img = vendor_boot header v4 + DTB + bootconfig（无 vendor ramdisk 时）
#
# 依赖：python3、tools/android/{bootimg,ramdisk}.py
set -euo pipefail

here="$(cd "$(dirname "$0")" && pwd)"
root="$(cd "$here/../.." && pwd)"
cd "$root"

if [ $# -ne 4 ]; then
    echo "usage: $0 <kernel-Image> <ramdisk> <dtb> <outdir>" >&2
    exit 2
fi
KERNEL=$1; RAMDISK=$2; DTB=$3; OUT=$4
mkdir -p "$OUT"

# ramdisk 统一成 gzip(cpío)：GKI 内核 CONFIG_RD_GZIP=y，最稳妥
if python3 tools/android/ramdisk.py detect "$RAMDISK" | grep -q 'inner: cpio-newc'; then
    GEN="$OUT/generic.cpio.gz"
    python3 tools/android/ramdisk.py repack "$RAMDISK" -o "$GEN"
else
    # 已是压缩格式直接透传（调用方需确认内核支持对应 RD_*）
    GEN="$RAMDISK"
fi

BC="$OUT/bootconfig.txt"
cat > "$BC" <<'EOF'
androidboot.hardware = armemu
androidboot.console = ttyAMA0
androidboot.bootreason = powerkey
EOF

python3 tools/android/bootimg.py pack-boot     --kernel "$KERNEL" -o "$OUT/boot.img"
python3 tools/android/bootimg.py pack-init-boot --ramdisk "$GEN"   -o "$OUT/init_boot.img"
python3 tools/android/bootimg.py pack-vendor-boot --dtb "$DTB" --bootconfig "$BC" \
        --page-size 4096 -o "$OUT/vendor_boot.img"

echo "== $OUT =="
ls -l "$OUT"/boot.img "$OUT"/init_boot.img "$OUT"/vendor_boot.img
echo "启动: ./build/armemu androidboot $OUT/boot.img --vendor-boot $OUT/vendor_boot.img --init-boot $OUT/init_boot.img"
