#!/usr/bin/env python3
"""make_vendor_img.py — 生成 arm-emu 自建最小 vendor 分区镜像（波22）

背景（docs/android/L4B-STATUS.md §18）：GSI 只含 system.img，Android init 走到
SEPolicy 编译时依次需要：
  /vendor/etc/selinux/plat_sepolicy_vers.txt   （mapping 版本，决定
        /system/etc/selinux/mapping/<ver>.cil 的选择；实测值格式为 "<sdk>.0"，
        与模拟器 vendor.img 的 "34.0\\n" 一致，且 GSI 存在 mapping/34.0.cil）
  /vendor/etc/selinux/vendor_sepolicy.cil      （secilc 编译输入，缺失即
        LOG(ERROR) "Missing ..." 并放弃编译）
  /vendor/etc/selinux/plat_pub_versioned.cil  （同上）
本脚本以 staging 目录 + mke2fs(-d) 生成 raw ext4 镜像，可复现，不改 GSI
system.img。默认策略为**最小空 vendor 域**（不引用任何 plat 符号，避免与 GSI
plat_sepolicy.cil 符号集不匹配），靠 init 自身调 /system/bin/secilc 编译。

用法:
  tools/android/make_vendor_img.py [-o build/android/vendor.img]
      [--stage build/android/vendor-root]
      [--vers 34.0] [--size-mb 16]
      [--system-img tools/assets/gsi-system.img]
      [--check-system-img]   # 校验 vers 在 system 的 mapping/ 中存在
"""
from __future__ import annotations

import argparse
import hashlib
import os
import shutil
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.normpath(os.path.join(HERE, "..", ".."))

# 最小 vendor 策略：空 block，仅声明块名。不引用 plat 符号，secilc 可独立编译。
# 注意：secilc 的 CIL 词法只认 ';' 行注释；AOSP 源码里的 "(comment ...)" 是
# checkpolicy/CIL 扩展形式，实测本机 GSI 的 secilc 报 "Unknown keyword comment"
# （build/w22-android-full.log），故不使用。
#
# 波23 增补（根因修复，见 docs/android/L4B-STATUS.md §20）：
#   ACK android14-6.1 内核 CONFIG_DEVTMPFS=n（build/android/kconfig.txt），
#   GSI ramdisk 的 /init 只能 fallback：mount("tmpfs","/dev","tmpfs",...) +
#   mknod("/dev/null",S_IFCHR|0666,makedev(1,3))（字符串实测于 ramdisk /init）。
#   plat_sepolicy.cil 用 fsuse trans 把 tmpfs/devtmpfs inode 分别标成
#   tmpfs:s0 / device:s0（L69-70），因此 /dev/null 失去 file_contexts 里
#   null_device 标签；而 plat 对 kernel->tmpfs chr_file 仅有 write/getattr/
#   relabelto（L13127/L23423），无 read/open/ioctl。init(pid=1) 在
#   enforcing 开启后首次读 /dev/null 即被拒 -> panic exitcode=0x100
#   （build/w22-android-full2.log L35.591018）。
#   此处补 kernel 域对 tmpfs 的常规文件权限（仅模拟器环境；等价于真实设备
#   ueventd/restorecon 完成前的早期窗口）。理想根治是启用 devtmpfs + 预置
#   节点 restorecon，但本内核 config 不可改，故以最小 allow 收口。
VENDOR_CIL = b"""; armemu wave23 minimal vendor policy (empty vendor domain)
; kernel-domain early /dev access on tmpfs (no CONFIG_DEVTMPFS -> init mounts tmpfs)
(block vendor)
(allow kernel tmpfs (chr_file (read write open getattr ioctl)))
(allow kernel tmpfs (blk_file (read write open getattr ioctl)))
(allow kernel tmpfs (lnk_file (read getattr)))
(allow kernel tmpfs (file (read write open getattr append)))
(allow kernel tmpfs (dir (read write open getattr search add_name remove_name)))
; wave31: allow init's exec_background to run /system/bin/logcat and
; transition into the existing dumpstate domain (which already may read
; logd sockets). Environment forensics bypass, not real-device semantics.
(allow init logcat_exec (file (read getattr map execute open watch watch_reads)))
(typetransition init logcat_exec process dumpstate)
(allow dumpstate logcat_exec (file (entrypoint)))
; wave34: CONFIG_DEVTMPFS=n -> /dev is tmpfs; the /dev/cgroup_info created by
; first-stage init inherits device:s0, but libprocessgroup must read cgroup.rc.
; plat_file_contexts maps it to cgroup_rc_file and plat policy already allows
; domain read/open there; permit init restorecon relabel of this tmpfs node.
; Emulator-only environment bypass, not real-device semantics.
(allow init device (dir (relabelfrom relabelto)))
(allow init device (file (relabelfrom relabelto)))
(allow init cgroup_rc_file (dir (relabelto)))
(allow init cgroup_rc_file (file (relabelto)))
; Fallback (wave34): if restorecon above cannot relabel the tmpfs node at
; runtime, netd must still read the mislabeled device:s0 cgroup.rc to get
; past its startup CgroupGetControllerPath() check. Emulator-only bypass;
; real devices use devtmpfs and never hit this. Remove once relabel verified.
(allow netd device (dir (search)))
(allow netd device (file (read getattr open ioctl lock map watch watch_reads)))
; wave35: init-spawned logcat runs in dumpstate and mirrors the crash/main
; ring buffers to /dev/kmsg.  With CONFIG_DEVTMPFS=n /dev is tmpfs, so the
; kmsg node is labeled tmpfs:s0 (not kmsg_device).  Emulator-only forensics
; bypass, not real-device semantics.
(allow dumpstate tmpfs (chr_file (write getattr open ioctl lock append map)))
; wave38: with CONFIG_DEVTMPFS=n /dev/kmsg is matched by plat_file_contexts
; as kmsg_device:s0 (measured AVC tcontext=u:object_r:kmsg_device:s0), so in
; addition to tmpfs allow dumpstate(logcat) write kmsg; otherwise
; `logcat -b main -f /dev/kmsg` cannot mirror the main buffer to serial.
; Emulator forensics bypass, not real-device semantics.
(allow dumpstate kmsg_device (chr_file (read write open getattr ioctl lock append map)))
; wave38b: alternate logcat output channel to /dev/console (serial); needed
; because -f /dev/kmsg exits 1 in this environment. Emulator forensics bypass.
(allow dumpstate console_device (chr_file (read write open getattr ioctl lock append map)))
; wave38f: app_process -classpath /vendor/etc/armemu/armtest.dex transitions
; into the zygote domain (zygote_exec label); allow reading the injected dex
; and its parent dirs. Emulator forensics bypass, not real-device semantics.
(allow zygote vendor_file (dir (read search getattr open)))
(allow zygote vendor_file (file (read getattr open map)))
; wave35 forensics: let crash_dump produce a tombstone for surfaceflinger
; (abort message + native backtrace) instead of being blocked at /data.
(allow crash_dump system_data_root_file (dir (read search getattr open watch watch_reads)))
(allow crash_dump tombstone_data_file (dir (read write search add_name remove_name open getattr)))
(allow crash_dump tombstone_data_file (file (read write create getattr open)))
(allow crash_dump surfaceflinger (process (ptrace)))
; wave45 forensics: keystore2 crashes with SIGSEGV@0 but tombstoned never got a
; backtrace because crash_dump was AVC-denied ptrace on the keystore domain
; (build/w43/long-j0-w43.tee: "avc: denied { ptrace } ... tcontext=u:r:keystore:s0").
; Allow it so crash_dump can attach and write a tombstone, same as the
; surfaceflinger rule above. Forensics bypass, not real-device semantics.
(allow crash_dump keystore (process (ptrace)))
; wave46: vendor rc actions run in the vendor_init domain (measured AVC
; scontext=u:r:vendor_init:s0). (1) init.svc.<svc> status properties: only a few
; names are listed explicitly in plat_property_contexts (init_service_status_prop);
; the rest fall under the init_service_status_private_prop prefix, which vendor_init
; cannot read (AVC measured), and property triggers on them never fired from vendor
; rc (w46/w46b: only the zygote trigger produced output). Allow reads so headless
; stop triggers work. Emulator-only bypass, not real-device semantics.
(allow vendor_init init_service_status_private_prop (file (read getattr map open)))
(allow vendor_init init_service_status_prop (file (read getattr map open)))
; (2) vendor rc must set persist.init.dont_start_class.<class> (default_prop) at
; early-init; measured AVC denied vendor_init set/read on default_prop. Allow both,
; used to block autostart of HAL-less services (keystore2/system_suspend).
; Emulator-only bypass, not real-device semantics.
(allow vendor_init default_prop (property_service (set)))
(allow vendor_init default_prop (file (read getattr open)))
"""

# plat_pub_versioned：真实设备此文件由构建系统生成（含 versioned roletype/
# typeattribute），本波只需存在且语法合法，故给空 block。
PLAT_PUB_VERSIONED_CIL = b"""; armemu wave22 placeholder plat_pub_versioned (empty block)
(block plat_pub_versioned)
"""

# 波26：vendor 文件上下文。此前自建 vendor.img 无 file_contexts，vdb 根
# inode（ino=2）始终 tcontext=unlabeled，init/vendor_init/ueventd/apexd 遍历
# "/" 持续 AVC denied（build/w25-oowarn.log）。libselinux 的
# selinux_android_file_context_handle() 会加载 /vendor/etc/selinux/
# vendor_file_contexts；条目按「先匹配先生效」排序，故具体路径置于 "/" 之前。
# 标签全部复用 plat 已有类型，不引入新类型，避免与 GSI 策略符号集冲突。
VENDOR_FILE_CONTEXTS = b"""# armemu wave26 minimal vendor file contexts
/etc/selinux(/.*)?        u:object_r:sepolicy_file:s0
/etc(/.*)?                u:object_r:vendor_configs_file:s0
/dev/vdb[0-9]*            u:object_r:block_device:s0
/dev/vdc[0-9]*            u:object_r:block_device:s0
/dev/block(/.*)?          u:object_r:block_device:s0
/dev(/.*)?                u:object_r:device:s0
/                         u:object_r:vendor_file:s0
# wave44: /dev/vdc = userdata partition. /data internal labels are NOT here
# (vendor_file_contexts only applies to /vendor): they come from GSI
# /system/etc/selinux/plat_file_contexts (/data -> system_data_file,
# /data/media/.* -> media_rw_data_file); the empty-image root inode is
# pre-baked as system_data_file:s0 by make_userdata_img.py.
"""


def check_mapping(system_img: str, vers: str) -> bool:
    """用 debugfs 列 /system/etc/selinux/mapping，确认 <vers>.cil 存在。"""
    try:
        out = subprocess.run(
            ["debugfs", "-R", "ls -l /system/etc/selinux/mapping", system_img],
            capture_output=True, text=True, check=False).stdout
    except FileNotFoundError:
        print("debugfs 不可用，跳过 mapping 校验", file=sys.stderr)
        return True
    name = vers + ".cil"
    ok = name in out
    if not ok:
        print("警告：%s 中不存在 mapping/%s（init 将找不到映射文件而 secilc 失败）"
              % (system_img, name), file=sys.stderr)
    else:
        print("mapping 校验通过：mapping/%s 存在" % name)
    return ok


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("-o", default="build/android/vendor.img")
    ap.add_argument("--stage", default="build/android/vendor-root")
    ap.add_argument("--vers", default="34.0",
                    help="plat_sepolicy_vers.txt 内容（默认 34.0，对应 SDK34 mapping/34.0.cil）")
    ap.add_argument("--size-mb", type=int, default=16)
    ap.add_argument("--system-img", default="tools/assets/gsi-system.img")
    ap.add_argument("--check-system-img", action="store_true")
    # 波30：允许注入自建 vendor 环境（不属 GSI）：build.prop 与 /etc/init/*.rc。
    #   用法：--build-prop tools/android/assets/armemu_build.prop
    #         --init-rc armemu_force.rc=tools/android/assets/armemu_force.rc
    ap.add_argument("--build-prop", default="")
    ap.add_argument("--init-rc", action="append", default=[], metavar="NAME=PATH")
    # 波37：允许注入任意文件（--file REL=PATH）与符号链接
    # （--symlink LINK=TARGET，TARGET 为 guest 内绝对路径）。
    # 用途：把 w34 的 statsd 修复（/vendor/lib64/libstatssocket.so ->
    # /apex/com.android.os.statsd/lib64/libstatssocket.so）纳入可复现构建，
    # 不再依赖对历史镜像的临时 debugfs 修改。
    ap.add_argument("--file", action="append", default=[], metavar="REL=PATH")
    ap.add_argument("--symlink", action="append", default=[], metavar="LINK=TARGET")
    a = ap.parse_args()

    stage = os.path.join(ROOT, a.stage)
    out = os.path.join(ROOT, a.o)
    if os.path.isdir(stage):
        shutil.rmtree(stage)
    os.makedirs(os.path.join(stage, "etc", "selinux"))

    # 波45：最小 device VINTF manifest。GSI 只含 system.img，自建 vendor 必须
    # 提供该文件，否则 libvintf details::Get 在解析失败时返回 nullptr
    # （VintfObjectUtils.h），keystore2 get_hidl_instances() 直接解引用该
    # shared_ptr -> SIGSEGV@0（实测 build/w43/long-j0-w43.tee L499 起）。
    # 本环境无 vendor HAL，故内容为空 manifest（仅声明 type=device）。
    manifest_path = os.path.join(HERE, "assets", "vendor_vintf_manifest.xml")
    with open(manifest_path, "rb") as f:
        vendor_vintf_manifest = f.read()

    files = {
        "etc/selinux/plat_sepolicy_vers.txt": (a.vers + "\n").encode(),
        "etc/selinux/vendor_sepolicy.cil": VENDOR_CIL,
        "etc/selinux/plat_pub_versioned.cil": PLAT_PUB_VERSIONED_CIL,
        "etc/selinux/vendor_file_contexts": VENDOR_FILE_CONTEXTS,
        "etc/vintf/manifest.xml": vendor_vintf_manifest,
    }
    if a.build_prop:
        files["build.prop"] = open(os.path.join(ROOT, a.build_prop), "rb").read()
    for spec in a.init_rc:
        name, path = spec.split("=", 1)
        files["etc/init/" + name] = open(os.path.join(ROOT, path), "rb").read()
    for rel, data in files.items():
        p = os.path.join(stage, rel)
        os.makedirs(os.path.dirname(p), exist_ok=True)
        with open(p, "wb") as f:
            f.write(data)

    # 波37：普通注入文件（与 --init-rc 同样按 guest 相对路径放置）
    for spec in a.file:
        rel, path = spec.split("=", 1)
        p = os.path.join(stage, rel)
        os.makedirs(os.path.dirname(p), exist_ok=True)
        with open(p, "wb") as f:
            f.write(open(os.path.join(ROOT, path), "rb").read())
    # 波37：符号链接（stage 内创建，mke2fs -d 会保留 soft link）
    for spec in a.symlink:
        link, target = spec.split("=", 1)
        p = os.path.join(stage, link)
        os.makedirs(os.path.dirname(p), exist_ok=True)
        os.symlink(target, p)

    if a.check_system_img:
        check_mapping(os.path.join(ROOT, a.system_img), a.vers)

    os.makedirs(os.path.dirname(out), exist_ok=True)
    cmd = ["mke2fs", "-q", "-F", "-t", "ext4", "-b", "4096",
           "-L", "vendor", "-d", stage, out, "%dM" % a.size_mb]
    subprocess.run(cmd, cwd=ROOT, check=True)
    # 波26：把 SELinux 上下文直接烧进 ext4 inode（xattr），不依赖 init
    # restorecon。原因：本环境 init 第二阶段的 vendor_file_contexts 虽已加载
    # （build/w26-android-run.log L272），但 vdb 根 inode(ino=2) 仍 unlabeled，
    # 说明此路径不经过递归 restorecon（真实设备镜像由构建系统预置 xattr）。
    # debugfs ea_set 会自行分配外部 xattr 块并维护 bitmap/checksum，
    # 写后 e2fsck -fn 无告警（build/w26-vendor-xattr-test.img 实测）。
    xattrs = [
        ("<2>", "u:object_r:vendor_file:s0"),          # vendor 根
        ("/etc", "u:object_r:vendor_configs_file:s0"),
        ("/etc/selinux", "u:object_r:vendor_configs_file:s0"),
        ("/etc/selinux/vendor_file_contexts", "u:object_r:file_contexts_file:s0"),
        ("/etc/selinux/vendor_sepolicy.cil", "u:object_r:sepolicy_file:s0"),
        ("/etc/selinux/plat_pub_versioned.cil", "u:object_r:sepolicy_file:s0"),
        ("/etc/selinux/plat_sepolicy_vers.txt", "u:object_r:vendor_configs_file:s0"),
        # 波45：VINTF manifest 及其父目录标 vendor_configs_file。
        # plat 策略 (allow domain vendor_configs_file (file (read getattr map open)))
        # 覆盖 keystore/audioserver/servicemanager 等所有 domain；若误标 vendor_file，
        # 只有 dir search、无 file read，读取会被拒。
        ("/etc/vintf", "u:object_r:vendor_configs_file:s0"),
        ("/etc/vintf/manifest.xml", "u:object_r:vendor_configs_file:s0"),
    ]
    if a.build_prop:
        xattrs.append(("/build.prop", "u:object_r:vendor_configs_file:s0"))
    for spec in a.init_rc:
        name, _ = spec.split("=", 1)
        xattrs.append(("/etc/init/" + name, "u:object_r:vendor_configs_file:s0"))
    # 波37：注入文件（--file/--symlink）及其父目录默认标 vendor_file。
    # 必要性（实测）：/vendor/lib64 目录 inode 未标时 tcontext=unlabeled，
    # 动态链接器 getattr/search 被拒，符号链接 libstatssocket.so 不可遍历
    # （build/w37/long-j0-w37c.tee：avc denied getattr path=/vendor/lib64）。
    labeled = {p for p, _ in xattrs}
    extra = []
    for spec in list(a.file) + list(a.symlink):
        rel = spec.split("=", 1)[0]
        parts = rel.strip("/").split("/")
        for i in range(1, len(parts) + 1):
            sub = "/" + "/".join(parts[:i])
            if sub not in labeled:
                extra.append((sub, "u:object_r:vendor_file:s0"))
                labeled.add(sub)
    xattrs.extend(extra)
    for path, ctx in xattrs:
        try:
            subprocess.run(["debugfs", "-w", "-R",
                            "ea_set %s security.selinux %s" % (path, ctx), out],
                           check=True, capture_output=True)
        except (FileNotFoundError, subprocess.CalledProcessError) as ex:
            print("警告：debugfs ea_set %s 失败（%s），退回仅 file_contexts" % (path, ex),
                  file=sys.stderr)
    sz = os.path.getsize(out)
    h = hashlib.sha256(open(out, "rb").read()).hexdigest()
    print("vendor 镜像: %s (%d bytes, sha256=%s)" % (a.o, sz, h))
    for rel, data in files.items():
        print("  %-42s %6d B  %r" % (rel, len(data), data.split(b"\n")[0][:52]))
    for spec in a.file:
        print("  %-42s (injected file)" % spec.split("=", 1)[0])
    for spec in a.symlink:
        link, target = spec.split("=", 1)
        print("  %-42s -> %s" % (link, target))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
