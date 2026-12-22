#!/usr/bin/env python3
"""check_userdata_assets.py — 波44 userdata 离线制备资产静态/离线校验

只做离线校验，不引导 Android、不挂载镜像：
  1) userdata.img：e2fsck -fn 干净；容量/inode/特性合理；稀疏率；
  2) SELinux xattr：根=system_data_file、/data/media[/0]=media_rw_data_file；
  3) 可重放：连续两次重跑 make_userdata_img.py，sha256 与 canonical 一致；
  4) fstab：vda/system、vdb/vendor、vdc/data 三行齐备，data 行为纯 ext4
     （无 fileencryption/quota/latemount），且 GSI fstab.ranchu 已剔除；
  5) DTB：virtio-blk@0a000800 节点 reg=0x0A00_0800/0x200、hwirq=SPI20；
  6) vendor_boot/init_boot：DTB 与 bootconfig(fstab_suffix=armemu) 就位。

用法:
  python3 tools/android/check_userdata_assets.py \
      --log build/w44/validate.log [--no-rebuild]
退出码 0 = 全部通过。
"""
from __future__ import annotations

import argparse
import gzip
import hashlib
import json
import os
import shutil
import struct
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.normpath(os.path.join(HERE, "..", ".."))
sys.path.insert(0, HERE)
sys.path.insert(0, os.path.join(ROOT, "tools"))
import ramdisk        # noqa: E402
import fdt_check      # noqa: E402

RESULTS = []


def rec(ok: bool, name: str, detail: str = "") -> bool:
    RESULTS.append((ok, name, detail))
    print("[%s] %s%s" % ("PASS" if ok else "FAIL", name,
                         (" — " + detail) if detail else ""))
    return ok


def sha256_of(path: str) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(8 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def run(cmd, **kw):
    return subprocess.run([str(c) for c in cmd], capture_output=True, text=True,
                          **kw)


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--image", default="build/android/userdata.img")
    ap.add_argument("--fstab-cpio", default="build/w44/generic-fstab3.cpio.gz")
    ap.add_argument("--dtb", default="build/w44/board-w44.dtb")
    ap.add_argument("--vendor-boot", default="build/w44/vendor_boot-w44.img")
    ap.add_argument("--init-boot", default="build/w44/init_boot-w44.img")
    ap.add_argument("--vendor-img", default="build/w44/vendor-w44.img")
    ap.add_argument("--expected-sha256", default="")
    ap.add_argument("--log", default="build/w44/validate.log")
    ap.add_argument("--no-rebuild", action="store_true")
    a = ap.parse_args()

    def P(p):
        return os.path.join(ROOT, p)

    # ---------- 1) e2fsck / dumpe2fs ----------
    img = P(a.image)
    if not rec(os.path.exists(img), "userdata 镜像存在", img):
        return finish(a)
    sz = os.path.getsize(img)
    alloc = os.stat(img).st_blocks * 512
    rec(sz == 3 << 30, "表观容量 = 3GiB", "%d bytes" % sz)
    rec(alloc < 64 << 20, "稀疏实占 < 64MiB",
        "%.2f MiB" % (alloc / (1 << 20)))

    ck = run(["e2fsck", "-fn", img])
    out = ck.stdout + ck.stderr
    rec(ck.returncode == 0 and "UNEXPECTED INCONSISTENCY" not in out
        and "WAS MODIFIED" not in out, "e2fsck -fn 干净",
        "rc=%d" % ck.returncode)

    dmp = run(["dumpe2fs", "-h", img]).stdout
    def field(name):
        for line in dmp.splitlines():
            if line.strip().startswith(name):
                return line.split(":", 1)[1].strip()
        return ""
    rec(field("Filesystem state") == "clean", "超块状态 clean",
        field("Filesystem state"))
    rec(field("Filesystem volume name").strip("<>") == "userdata",
        "label = userdata", field("Filesystem volume name"))
    feats = field("Filesystem features")
    rec("metadata_csum" in feats and "64bit" in feats and "extent" in feats,
        "ext4 特性 metadata_csum/64bit/extent", feats)
    icount, bcount = int(field("Inode count")), int(field("Block count"))
    rec(icount == 196608 and bcount == 786432, "inode/block 计数合理",
        "inodes=%d blocks=%d" % (icount, bcount))

    # ---------- 2) SELinux xattr ----------
    ea = run(["debugfs", "-R", "ea_get <2> security.selinux", img]).stdout
    rec("system_data_file:s0" in ea, "/data 根上下文 system_data_file:s0",
        ea.strip().splitlines()[-1] if ea.strip() else "?")
    ls = run(["debugfs", "-R", "ls -l /media", img]).stdout
    rec(any(line.split()[-1:] == ["0"] for line in ls.splitlines() if line.strip()),
        "预置 /data/media/0", ls.strip().replace("\n", " | "))
    ea0 = run(["debugfs", "-R", "ea_get /media/0 security.selinux", img]).stdout
    rec("media_rw_data_file:s0" in ea0, "/data/media/0 上下文 media_rw_data_file:s0",
        "")

    # ---------- 3) 可重放 ----------
    if not a.no_rebuild:
        tmp_a = P("build/w44/.validate-userdata-a.img")
        tmp_b = P("build/w44/.validate-userdata-b.img")
        r1 = run([sys.executable, os.path.join(HERE, "make_userdata_img.py"),
                  "--seed-dirs", "-o", tmp_a])
        r2 = run([sys.executable, os.path.join(HERE, "make_userdata_img.py"),
                  "--seed-dirs", "-o", tmp_b])
        if r1.returncode == 0 and r2.returncode == 0:
            ha, hb, hc = sha256_of(tmp_a), sha256_of(tmp_b), sha256_of(img)
            rec(ha == hb == hc, "连续两次重建与 canonical sha256 一致",
                "a=%s b=%s canon=%s" % (ha[:12], hb[:12], hc[:12]))
        else:
            rec(False, "重建脚本执行失败",
                "r1=%d r2=%d" % (r1.returncode, r2.returncode))
        for t in (tmp_a, tmp_b):
            if os.path.exists(t):
                os.unlink(t)
    if a.expected_sha256:
        rec(sha256_of(img) == a.expected_sha256, "canonical sha256 与预期一致",
            sha256_of(img))

    # ---------- 4) fstab ----------
    dec = gzip.decompress(open(P(a.fstab_cpio), "rb").read())
    entries = list(ramdisk.cpio_parse(dec))
    names = [n for n, _, _ in entries]
    rec(not any("fstab.ranchu" in n for n in names),
        "GSI fstab.ranchu 已剔除", "")
    fstab_text = ""
    for n, mode, payload in entries:
        if n.endswith("fstab.armemu"):
            fstab_text += payload.decode("latin1")
    rows = {}
    for line in fstab_text.splitlines():
        if not line or line.startswith("#"):
            continue
        cols = line.split("\t")
        if len(cols) >= 5:
            rows[cols[1]] = cols
    ok = ("/system" in rows and rows["/system"][0] == "/dev/block/vda"
          and "/vendor" in rows and rows["/vendor"][0] == "/dev/block/vdb"
          and "/data" in rows and rows["/data"][0] == "/dev/block/vdc")
    rec(ok, "fstab 设备名 vda/vdb/vdc 齐备", json.dumps(rows, ensure_ascii=False))
    if "/data" in rows:
        dev, mnt, typ, mntf, fsf = rows["/data"][:5]
        rec(typ == "ext4" and "wait" in fsf and "check" in fsf
            and "fileencryption" not in fsf and "quota" not in fsf
            and "latemount" not in fsf,
            "/data 行为纯 ext4（可读优先，无 FBE/quota）",
            "type=%s flags=%s" % (typ, fsf))

    # ---------- 5) DTB ----------
    dtb = open(P(a.dtb), "rb").read()
    try:
        root = fdt_check.parse(dtb)
        nodes = fdt_check._named(root, "virtio-blk@0a000800")
        ok = len(nodes) == 1
        if ok:
            nd = nodes[0]
            reg = nd["props"].get("reg", b"")
            irq = nd["props"].get("interrupts", b"")
            want_reg = struct.pack(">II", 0x0A000800, 0x200)
            want_irq = struct.pack(">III", 0, 20, 4)   # SPI20 → 全局 IRQ 52
            ok = reg == want_reg and irq == want_irq
            detail = "reg=%s irq=%s" % (reg.hex(), irq.hex())
        else:
            detail = "节点数=%d" % len(nodes)
    except Exception as ex:                      # noqa: BLE001
        ok, detail = False, repr(ex)
    rec(ok, "DT 节点 virtio-blk@0a000800 reg/IRQ 正确", detail)
    rec(b"virtio-blk@0a000200" in dtb and b"virtio-blk@0a000600" in dtb,
        "DT 同时含 vda/vdb 槽节点", "")

    # ---------- 6) boot 资产 ----------
    vb = open(P(a.vendor_boot), "rb").read()
    rec(b"virtio-blk@0a000800" in vb, "vendor_boot 内嵌 DTB 含 vdc 节点", "")
    rec(b"androidboot.fstab_suffix = armemu" in vb,
        "vendor_boot bootconfig fstab_suffix=armemu", "")
    ib = open(P(a.init_boot), "rb").read()
    rec(ib.startswith(b"ANDROID!"), "init_boot 头合法", "")
    try:
        rd = ramdisk.decompress(ib[0x1000:])
        rec(ramdisk.is_cpio(rd), "init_boot ramdisk 为 cpio-newc", "")
    except Exception as ex:                      # noqa: BLE001
        rec(False, "init_boot ramdisk 解析", repr(ex))
    vi = open(P(a.vendor_img), "rb").read()
    rec(b"/dev/vdc[0-9]*" in vi, "vendor file_contexts 含 /dev/vdc 标签", "")
    rec(b"armemu_force_w44.rc" in vi, "vendor 注入 w44 rc", "")

    return finish(a)


def finish(a) -> int:
    n_fail = sum(1 for ok, _, _ in RESULTS if not ok)
    print("\n==== check_userdata_assets: %d 项, %d 失败 ===="
          % (len(RESULTS), n_fail))
    logp = os.path.join(ROOT, a.log)
    os.makedirs(os.path.dirname(logp), exist_ok=True)
    with open(logp, "w") as f:
        for ok, name, detail in RESULTS:
            f.write("[%s] %s — %s\n" % ("PASS" if ok else "FAIL", name, detail))
        f.write("summary: total=%d fail=%d\n" % (len(RESULTS), n_fail))
    print("日志: %s" % a.log)
    return 1 if n_fail else 0


if __name__ == "__main__":
    raise SystemExit(main())
