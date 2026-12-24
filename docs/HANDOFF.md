# arm-emu 交接文档（HANDOFF）

> 用途：**每次开发迭代先读本文件**，再按「5. 下一步」开工。
> 每轮结束后必须**更新本文件的进度区（第 4 节）**，保持与实际代码/测试一致。
> 最近更新：2026-12-24（**波54：`SurfaceFlingerAIDL` 等待定性 + 三路径评估，未取得 PMS**
> ——①【实测】等待性质＝无限：`libbinder.so` `waitForService`（0x831b0–0x831e4）无超时出口；
> w54 长跑 `build/w54/run-long.tee` 连续 75.3 s guest / 76 条等待、`PackageManager|dexopt|Start proc`=0，
> system_server pid186 主线程（tid=186）未被 watchdog 杀死；②【实测】阻断 PMS 的顺序证据＝services.jar
> `startBootstrapServices` 中 `StartDisplayManager(DMS)`→`WaitForDisplay`→`StartPackageManagerService`，
> DMS `<init>` 首个 SF 调用 `SurfaceControl.getCompositionColorSpaces()`→`waitForService`；
> ③【实测】GSI 无 composer HWC/Gralloc/EGL（VINTF 亦无），SF main 反汇编证实先 `SurfaceFlinger::init()`
> 后注册 `SurfaceFlingerAIDL`（0x3ae0c4 vs 0x3ae224）⇒让 SF 自启到不了注册；④【实测】新风险＝DMS
> `onBootPhase(PHASE_WAIT_FOR_DEFAULT_DISPLAY)` 超时会抛 RuntimeException，故「仅注册 stub」会把干净阻塞
> 变成崩溃；⑤路径评估：(a) headless `ISurfaceComposer` shim（事务码 6/7/12/13/47 等，2–3 人日）为推荐方向，
> (b) dummy HWC 不足以单独成立（仍需 Gralloc+arm64 EGL/GLES，≥D1），(c) 属性旁路不可行；本波未改 core/tests、
> 未实施 stub。详见 L4B-STATUS §54。
>
> 前一轮 2026-12-24（**波53：清除 `ISystemSuspend/default` 等待 + libm FNMUL 修复**
> ——①【实测】等待链：system_server pid183 `Waited one second for android.system.suspend.ISystemSuspend/default`，servicemanager lazy-start、
> init `ctl.interface_start` 找不到；②【实测】GSI 已含 `/bin/hw/android.system.suspend-service`（AIDL 主路径）+ rc（class early_hal）+
> VINTF aidl fqname，反汇编 main 证实同时注册 AIDL/HIDL；根因＝我方 w46b rc
> `persist.init.dont_start_class.early_hal=1` 连坐禁用（trace-open=0）；③【实测】处置＝`armemu_force_w53.rc` late-fs 显式 `start system_suspend`，
> run-t2 服务注册成功；④【实测】t3 越过等待，system_server 进入
> `startBootstrapServices`，在 DisplayManagerService→Spline 命中 libm
> `hypot+480 fnmul d3,d5,d5=0x1E6588A3` SIGILL；⑤修复＝core/arm64.c 标量
> FNMUL（0x7F20FC00==0x1E208800；乘积位型翻符号，Unicorn oracle 23 例），
> 单测 test_scalar_fnmul_w53；⑥【实测】t4（12e9/wall 825.9s/err=0）DMS 未再 SIGILL，
> 新阻塞＝system_server 等待 `SurfaceFlingerAIDL`（SF 缺 HWC 启动必 abort，§31.6），
> PackageManager 计数=0；⑦回归 check/diff/boottest/android_check/stress/Debian 全
> RC=0，fpvec 1435/1435，Debian sha 与基线一致。详见 L4B-STATUS §53。
>
> 前一轮 2026-12-24（**波52：越过 libEGL preload abort + system_server 首次长存活**
> ——①【实测】渲染栈清点：GSI `system.img` 只有 EGL/GLES loader，无 `egl/` 目录、
> 无 swiftshader/angle/emulation；本地模拟器 vendor 的 `_emulation/_angle` 依赖 goldfish pipe
> （core 未建模）；宿主仅 x86_64 SwiftShader/Mesa ⇒ 无 arm64 Android 软件 EGL/GLES。
> ②【实测】采用属性规避 `ro.zygote.disable_gl_preload=true`（自建 vendor build.prop；
> AOSP ZygoteInit 原生开关，policy 允许 vendor_init set zygote_config_prop），kmsg 实证
> `gl_preload_disable=true`；③【实测】preload 首次完整走完（`Preloading resources`→
> `preloaded 41/64`→`Preloading shared libraries`→`Warmed up JCA providers`→
> `Called ZygoteHooks.endPreload`→`end preload`），`couldn't find an OpenGL`=0，
> system_server pid 191 fork 成功；④【实测】新阻塞两处 SIGILL：libhwui
> `SkTypeface_FreeType::MakeFromStream+2280` 命中 `fminnm s0,s0,s1`(0x1E217800)、
> libart `GarbageCollector::DumpPerformanceInfo+360` 命中 `fcvtzu x0,d0,#10`
> (0x9E59D800)；⑤修复＝core/arm64.c 新增标量 FMAXNM/FMINNM（NaN 语义按 Unicorn oracle）
> 与定点 FCVTZS/FCVTZU，各带单测；⑥【实测】C 轮跑满 12e9/wall 881s err=0，
> system_server 全程存活、无新 Fatal，末尾等待 `ISystemSuspend/default`（power HAL
> 缺失）；PackageManager 证据未取得；⑦回归 check/diff/boottest/android_check/stress/
> Debian 全 RC=0，fpvec 1435/1435，Debian 哈希与基线一致。详见 L4B-STATUS §52。）
> 前一轮 2026-12-24（**波51：钉死资源名缓冲构建缺陷 + 冲 Preload done（未取得，新阻塞 EGL）**
> ——①【实测】0x783fb4fa7c＝libicuuc `ucnv_fromUnicode_UTF8_72` 的 `strb w15,[x10],#1`
> （UTF-16→UTF-8）；但失败窗口 ICU 源 UChar 已损坏，症状点非根因；②【实测】首错在
> ART `String::ToCharArray`（libart+0x321288）`stp q0,q1,[x14],#0x20`（PC art+0x321454）
> 跨页 store：第二段 12B 落未映射 VA 页 0x12e27000 → 数据中止→内核补页清零→原指令重试；
> 模拟器 post-index 写回早于访存，重试写到 x14+0x20＝PA 0x7451800c，形成「前 26 字正确
> ＋断口 6 NUL＋错位 tail」；③【实测】Unicorn oracle 故障瞬间 x14=0x2ff0 保持、arm-emu
> 修复前=0x3010，单测修复前 FAIL／后 ok；④修复＝core/arm64.c SIMD/FP LDP/STP
> post-index 写回延后至两次访存成功；⑤修复后原 NPE 消失（同窗口 encode 名字正确），
> zygote 推进 guest 02:17 `Preloading resources...`；⑥新阻塞＝libhwui
> `SkPaint::setColor` `ucvtf v0.4s,v0.4s`（0x6E21D800）SIGILL，本波补齐 vector
> UCVTF/SCVTF（单测+Unicorn lane 对拍通过）；⑦再后 libEGL abort
> `couldn't find an OpenGL ES implementation…`（缺 persist.graphics.egl/ro.hardware.egl/
> ro.board.platform 与 EGL HAL；调用链 ZygoteInit.maybePreloadGraphicsDriver→
> nativePreloadGraphicsDriver→libEGL，system_server/PackageManager 未获启动机会），
> `Preload done` 仍未取得；⑧回归 make check/boottest/
> android_check/stress/Debian 全 RC=0，fpvec 1435/1435、Debian 哈希与基线一致。
> 详见 L4B-STATUS §51。）
> 前一轮 2026-12-23（**波49：归因并修复单结构 LD1/ST1 lane 地址缺陷，越过 ART
> `LinkMethods` 野指针**——①【实测】写出者＝libart `ImageHeader::VisitPackedImTables<
> DoRelocateSpaces<8,true>::lambda>` 的 `st1 {v5.d}[1],[x17]` 等编码（runtime VA=
> sym+0x75ad400000，实测 `pc=0x75ad8ba3ec` 对应符号 VA `0x4ba3ec`）；②根因＝模拟器把 `<index>`
> 误加到内存地址（旧 `addr=base+(idx*n+s)*esz`），架构语义地址=[Xn]+s*esz，index 只选
> lane；③修复后 w49f 不再出现 `far=0xdfaf3e70` 的 LinkMethods SEGV，zygote 推进到
> guest 02:14 的 Java 层 `ExceptionInInitializerError`（libphonenumber 资源查找得 null，
> ext.jar 实含 `…/timezones/data/map_data`，疑 BootClassLoader 路径未命中）并 fork
> system_server；④资产核对 13/13 art↔oat checksum/version 全 OK
> ⇒排除资产不匹配；⑤回归 make check/boottest/android_check/stress/debian RC=0、
> fpvec 1435/1435、Debian 哈希与基线一致；⑥`Preload done` 仍未取得，下一阻塞＝
> BootClassLoader 对 libphonenumber `map_data` 资源查找未命中。详见 L4B-STATUS §49。）
> 前一轮 2026-12-23（**波48：mmap/映射语义审计 + boot image 映射定位**——①实测 arm-emu
> **无 guest mmap syscall 层**，EL0 SVC 全部交真实 guest Linux 内核，模拟器只负责 MMU
> stage-1/内存后备；②实测 `0x726da688`＝ART 自建 **MAP_FIXED 文件映射**
> `mmap(0x72621000,0x1e8000,R,MAP_PRIVATE|MAP_FIXED,fd=boot-framework.oat,off=0)`→ret
> 同值，VA-base=0xb9688 落 `.rodata`，内容逐字节=OAT 文件；③ART 布局自洽（解压镜像
> 0x70e23000/0x7118e000，delta=+0xE23000；期望 oat=0x717fe000+delta=0x72621000 与实际
> 一致）⇒ 排除「模拟器 mmap 语义致布局错乱」；④坏指针在 guest 堆 `class->methods_`
> 数组（PA 0x763d2420），直读见**已重定位/未重定位/OAT 混和**指针；⑤修复确定性缺陷
> `mmu_top_level`（VA_BITS<31 层级选错）+双向单测；⑥`Preload done` 仍未取得
> （w48b far=0xdfaf3e70 同点同 far）。回归 make check/boottest/android_check/stress
> RC=0、fpvec 1435/1435、Debian 哈希与基线一致。详见 L4B-STATUS §48。）
> 前一轮 2026-12-23（**波46：降噪 + 冲 Preload done（未取得）**——①高负载分支
> （load 23.7→15，长转后台）；②实测 Android 14 init **禁止跨 treble 边界 override**
> /system 服务（`audioserver/keystore2` uid 仍为原定义 1041/1017），w46 的 property
> 触发器也未观测到触发；w46b 改用 `persist.init.dont_start_class.early_hal=1`
> 阻断 keystore2 class 自启并加通配触发器诊断；③w46 长跑 `-Xusejit:false` 生效但
> zygote 仍在 guest ~215s 被 **Jit thread pool SEGV_ACCERR far=0x726da690** 打死
> （libart `LinkMethodsHelper::LinkMethods` 指令 `ldr w8,[x22,#8]`），与 w38/w43 同构，
> **`Preload done` 未取得**；④大 ring 取证命中第一现场：Jit 线程 `ldr w9,[x9,#4]`
> 读野 ArtMethod*（w46 ACCERR 0x726da690 / w46b MAPERR 0x481509e06，同线程不同野值）；
> ⑤触发器不触发根因＝vendor_init 域 AVC 拒读 private `init.svc.*`/拒写 default_prop，
> 已加 CIL 放行；w46d 定稿实测 keystore2 全程 0 启动、audioserver 首次崩溃即停、
> 独立 Fatal 仅 4 起（对照 w43：83）；低负载 w46e `--max 16e9` 跑满
> cycles=15,999,785,978/wall 1388.6s 仍无 Preload done（每周期 Jit 崩，far 各不同）；
> ⑥regression 快速项 RC=0。
> 下一阻塞＝LinkMethods 野指针根因（非确定性，未定到 ISA/访存缺陷）。详见 L4B-STATUS §46。）
> 前一轮 2026-12-22（**波37：zygote 单次连续常驻 ≥60s 达成**
> （w37h 68.4s / w37i 66.5s）——①定性 `override` 未见效根因＝init 拒绝
> 跨 treble 边界的 system↔vendor override；②本轮 netd 非自身 exit(1)，
> 而是 zygote 死亡后其 rc onrestart 级联 SIGKILL（与波34 分支不同）；
> ③补三项 ISA 缺口：SIMD&FP LDR(literal) S/D/Q、FCVTZS/ZU 标量 FP-lane
> 目的、SHLL/SHLL2；④vendor 停 SF（headless 规避）切断 SF→zygote 杀链；
> ⑤make_vendor_img.py 修复注入路径 xattr（statsd libstatssocket 可遍历）。
> 下一阻塞＝zygote ~175s 主动 exit_group(0)（疑 system_server 崩溃级联）。
> 回归 make check/boottest/android_check/stress RC=0（fpvec 1435/1435）、
> Debian serial_sha256 与基线一致。详见 L4B-STATUS §34。）
> 前一轮 2026-12-21（**波34：netd/statsd 死因闭环、四项 ISA 修复与
> zygote 常驻验证**——① netd `exit(1)`＝libprocessgroup 读 `/dev/cgroup_info/
> cgroup.rc` 被 SELinux 拒（`/dev` tmpfs 误标 `device:s0`），自建 vendor CIL
> 放行；② statsd `exit(1)`＝linker 找不到 `libstatssocket.so`，vendor 符号
> 链接到 APEX；③ netd SIGILL 补 LD2/3/4·ST2/3/4 后变址与 SCVTF(FP-lane)；
> ④ surfaceflinger/zygote SIGILL 补 FMOV 向量立即数与标量 FMADD 族。
> 回归 make check/boottest/android_check/stress RC=0（fpvec 1435/1435）、
> Debian 归一化串口一致。详见 L4B-STATUS §31。）
> 前一轮 2026-12-20（**波31：消除 32 位 zygote 依赖 + zygote 退出定性**——
> ①`ro.zygote=zygote64`＋分区级 `ro.vendor.product.cpu.abilist*`（全局直写被
> SELinux 拒）实测合成 `ro.product.cpu.abilist=arm64-v8a`、无 32 位 secondary；
> ②zygote ~9s 死因定性为内核 SLUB/maple 元数据损坏→Oops（runG pid207
> `kmem_cache_alloc_bulk+0xcc`，坏指针 `0x00262aa62bf8beaf`），与 §22.5 未结
> 污染同源、根因未定，**常驻未达成**；③顺带修复 CMGT/CMGE 寄存器版缺失与
> `.2d` 掩码移位 UB，补 `test_simd_cmgt_w31`；④回归 make check/boottest/
> android_check/stress RC=0（fpvec 1316/1316）、Debian 归一化串口一致。
> 详见 L4B-STATUS §28。）
> 前一轮 2026-12-19（**波26：FCSEL 及 init 路径剩余 ISA 缺口推进**——实现
> `FCSEL`（含 cond/NZCV）与扫描清单其余缺口族：`UCVTF`（标量 FP-lane）、
> `FMAX/FMIN`、`UADDW/UADDW2`、`CMHI`、`UQSUB`（含 FPSR.QC）、`CMTST`、
> `NEG(vector)`、`LD2/LD3/LD4/ST2/ST3/ST4`、`LDADD/LDADDA/LDADDL/LDADDAL`；
> 每项入 tools/simd_ref.py（独立 refmodel）+ fpvec_diff Unicorn 逐例对拍
> （**1316/1316**，较波25 新增 375 例，JIT TCG 全覆盖）+ test_core 单测
> （test_w26_isa_gaps）。**vdb 根 unlabeled AVC 修复**：vendor.img 用
> `debugfs ea_set` 把 `security.selinux` 烧进 ext4 inode（根→vendor_file），
> 并补 `/vendor/etc/selinux/vendor_file_contexts`；实测 `grep -c unlabeled`=0。
> 推进：init EL0 SIGILL 消除，系统到 **47.36s**（apexd-bootstrap exit 0、
> linkerconfig 失败非致命、prng_seeder、servicemanager）；下一阻塞＝
> `boringssl_self_test64` 干净退出非零触发 `reboot_on_failure`（无 SIGILL，
> 子项待捕），另 linkerconfig `SANITIZER_DEFAULT_VENDOR` 配置缺口。
> 回归 make check/boottest/android_check/stress RC=0（fpvec 1316/1316）、
> Debian 归一化串口一致。）
> 前一轮 **2026-12-19（波25：清除 ueventd spurious-fault 活锁**——根因＝模拟器未实现
> `AT` 地址翻译且 `PAR_EL1` 未注册（MRS 兜底读 0），Linux `__do_kernel_fault()` 的
> `is_spurious_el1_translation_fault()` 因此把所有 EL1 translation fault 判为伪故障、
> WARN 后 return 重放（非规范 FAR `0xfffead242fcb8bbf`，第一现场
> `kmem_cache_alloc_bulk+0xcc`）。修复＝注册 PAR_EL1 + 实现 AT stage1 写 PAR。修后
> 内核走真实 Oops（不再活锁）；用 `oops=warn`（vendor_boot DTB bootargs，未改
> system.img）越过 panic 后推进到 42.8s（ueventd/apexd 运行），新阻塞＝init EL0
> 未实现指令 `fcsel d8,d1,d0,lt`（波26）。上游 SLUB maple_node freelist 污染根因
> 仍未定位（该轮未复现）。回归 make check/boottest/android_check/stress RC=0
> （fpvec 941/941）、Debian raw sha 与归一化串口均一致。）
> 前一轮 **2026-12-18（波23：清除 init 读 /dev/null 的 AVC 拒绝**——根因三要素实证：
> ACK 内核 `CONFIG_DEVTMPFS=n` → GSI init 挂 tmpfs 于 `/dev` 并 mknod `/dev/null`
> （二进制字符串实测）；plat_sepolicy.cil fsuse trans 把 tmpfs inode 标成 `tmpfs:s0`，
> plat_file_contexts 的 `/dev/null→null_device` 仅 restorecon 生效；而 plat 对
> kernel→tmpfs chr_file 只有 write/getattr/relabel，无 read/open/ioctl → enforcing 后
> init(pid=1, kernel domain，正常) 首读即 denied。修复＝自建 vendor_sepolicy.cil 补
> `allow kernel tmpfs {chr_file,blk_file,lnk_file,file,dir}`，重建 vendor.img；未改
> system.img、未用 permissive。推进：AVC 消失，init 越过 enforcing，随即 SIGILL
> exitcode=0x4 panic（新阻塞，详见 L4B-STATUS §20.4）。回归 make check/diff/boottest/
> android_check/stress RC=0（fpvec 941/941）、Debian 归一化串口 239/239 一致。）
> 前一轮 **2026-12-17（波17：virtio-blk 设备 + Android /system 挂载**——slot1 `0x0A00_0200` virtio-mmio modern transport 落地 REQ_READ/WRITE/FLUSH，后端为宿主 raw image（pread/pwrite）；真核 ACK GSI 识别 `[vda] 4023080×512B` 并经 DT fstab/ramdisk fstab 挂载 GSI system.img（`EXT4-fs (vda): mounted filesystem without journal.`），波16 的 `Failed to mount required partitions early` 消失；Debian 真核同样识别 `[vda] 16384×512B`。顺带修复 AdvSIMD 标量 `movi d0,#imm`（0x2F 组，init 实测）与 cpio newc 对齐缺陷。下一阻塞：挂载后内核 `__arch_clear_user` 遍历失败未注入数据中止，模拟器恒等回落把用户 VA 当 PA → fatal err=3（详见 L4B-STATUS §14）。回归 make check/diff/boottest/android_check/stress RC=0、Debian 无盘基线 serial sha 逐字节一致。
> 前一轮 **2026-12-17（波16：清除 init 第一阶段 SIGSEGV**——根因是 IRQ/FIQ 异常进入时
> `take_exception()` 把 ELR/SPSR 写入来源 EL 银行（`elr_el[0]/spsr_el[0]`），内核在 EL1 `eret`
> 读到陈旧 `elr_el[1]`，落回用户指令中段（init!memset 跳过序言、x3 残留致 far=0x20 致命中止）；
> 修复为写目标 EL1 银行，双向单测 8 项（修复前负向对照 8 项全 FAIL）；推进中顺带补齐 AdvSIMD 逻辑
> 3-same ORR/EOR/ORN（旧掩码会把 EOR 误判成 AND）与 ADDP 标量 `addp Dd,Vn.2d`。SIGSEGV 消失后
> init 越过两次 SIGILL、完成 virtio 模块加载，最终因 FirstStageMain LOG(FATAL)
> `"Failed to mount required partitions early ..."`（无 virtio-blk/fstab，环境缺口）触发
> InitFatalReboot→`reboot(...,"bootloader")`；make cli/check/diff/boottest/android_check/stress
> 全 RC=0、Debian 真核 err=0 且串口 sha 逐字节一致（详见第 4/10 节）。
> 前一轮 **2026-12-17（波10：virtio-net 设备 + 宿主用户态后端**：net 槽 `0x0A00_0000` virtio-mmio v2 transport 落地（Feature=MAC(bit5)|STATUS(bit16)|VERSION_1(bit32)，净荷前缀 12B `virtio_net_hdr_v1`；Desc/Avail/Used=0x080/0x090/0x0A0——纠正旧稿 Avail 0x088/Used 0x090）；`core/virtio_net.c` 进程内 SLIRP 式 NIC/NAT（ARP 代理/ICMP echo 代答/UDP NAT/TCP 中继，gw_ip→127.0.0.1 重定向；普通 host socket、无 root/TAP/raw）；真核实测 ARP+UDP+TCP 双向：guest `UDP: recv n=25`、`TCP: connect 10.0.2.2:8080 OK`/`recv n=132`（HTTP 全文），日志 `build/w10-boot-net.log`、宿主侧 `build/w10-{udp,http}.log`，复现 `tools/net-demo.sh`。顺带修复 GICC PMR 优先级比较反向（真核 SPI 中断全丢）与 `timer_irq.asm` 旧 SP804 基址；`make check` RC=0（差分 51/51 + fpvec 842）、`make boottest` RC=0。前一轮 **2026-12-16（波9：设备模型 M9 基础改造收口（DEV-01/03/05）**：SP804 迁至 `0x0A00_4000`（IRQ 36/37 不变，真核 clocksource 探测正常）；DRAM 契约统一 1GiB（真核 `Memory: 97312K/1048576K`，后备 `0x8400_0000` mmap NORESERVE 惰性分配）；mkdtb 扩展 reserved-memory/virtio×3/fb，fdt_check 正反 20 节点全 PASS；fb 寄存器骨架 + simpledrm 实测注册 fb0（扫描区实测修正为 `0x5F00_0000`+no-map）；`make check`/`make boottest`/`stress.py` 全绿、真实 boot 3e9 JIT 关/开归一化串口一致（1.08×）。前一轮 **2026-12-14（波7d：MMU/真实内核路径 JIT 生效（VA→PA）**：`jit_fetch_pa()` 在 SCTLR.M=1 时走真实 `mmu_walk_core()` 四级页表解析 PA，TB 键带 TTBR0/TTBR1；写入与映射变更采用延迟合并失效（置脏+复位直链槽+`jit_seq`），维护指令按语义精确化。3e9 实测 hits **912.47M/2323.5M**（对照波7c 420），同轮 **1.07×**（368.89s vs 395.25s），串口归一化逐字节一致；`make check`/`make boottest`/`tools/stress.py` 全绿（日志 `build/wave7d-*`）。前一轮 **波7c：JIT 长跑稳定性 + SMC/异常压力 + 真实 boot 端到端验收**：SMC 自改写/4096 次维护风暴、EL0 UDF 与异步 IRQ 注入均与 JIT 交织双跑逐块等价；long_mix 3 轮关/开 cycles 恒等、≈2.0×；真实 busybox boot 归一化串口逐字节一致，JIT 端到端 ≈0.97×（MMU 开后回退解释器），`make check`/`make diff`/`make boottest` 全绿，日志 `build/wave7c-*.log`。前一轮 **波6：块级 TCG JIT——模板发射 + 直接块链接 + SMC 失效**。紧整数 7 轮中位 **1218.7M insn/s**（线程化 124.6M，9.78×；纯解释 75.9M，16.1×），阈值 ≥300M 达标；访存 231.2M（2.71×）；`make check`/`make diff`/`make boottest` 全绿，`ARMEMU_JIT=1` 差分 **51/51**，fib/test_boot 串口逐字节一致（日志 `build/bench-wave6-*.log`、`build/diff_jit.log`）。前一轮 **波5：JIT 原型 A——度量基线 + 线程化解释 + JIT 基础设施**）。新增可复现基准 `tools/programs/bench_int.asm`/`bench_mem.asm` + `tools/bench_runner.c` + `tools/bench.py`（多轮中位数、日志入 build/）；step() 改造为「解码结果缓存 + computed-goto」线程化（链首标签 + 命中直达，语义逐条等价），热路径小工具 always_inline、MMU-off 取指内联，紧整数 75.6→131.5M insn/s、访存 50.1→88.6M（同会话交替 1.73×/1.94×）；同时落地 JIT 骨架：codebuf（mmap RW → mprotect RX W^X 两步）、字节发射 API、TB lookup 切换点与统计、运行期开关 `ARMEMU_JIT`/`emu64_set_jit`（默认关）；可选最小 TCG 未做，留波6。`make check` RC=0 / 差分 51/51、`make boottest` RC=0；设计见 `docs/design/jit.md`。详见第 4 节）

## 1. 总目标（用户原意，不可收窄）
在 x86_64 Linux 上运行一台**从 0 自研的 ARM64 模拟器**，复现真机从加电到 App 的全链路计算行为：
真实 Linux 内核可引导、Android arm64 可运行、可安装 APK、可 root、可用 Frida hook 拿到与真机同源的调试数据；并具备指令级 trace/快照等真机不具备的观测能力。
- 顶层设计见 `docs/ARCHITECTURE-PROPOSAL.md`（纲领：契约核优先 / 语义单源+代码生成 / 双模态执行 / 宿主委托 / 确定性一等公民）。
- 迭代计划见 `docs/PLAN.md`。现状与既有分层见 `README.md`、`docs/ARCHITECTURE.md`。


## 2. 当前进度快照（历史快照，截至 2026-12-01；最新状态见文首与第 4 节）
- L1 内核 + L2 设备模型：✅ 全绿。
- **L3.1 引导协议层**：✅ Image 头解析 / DTB 构造与 x0 传递 / EL2→EL1 降落 / UART；修复 B/BL 解码位(bit31)、ERET 跨 EL 缺陷；`make boottest` 通过。
- **L3.2-A**：✅ LDP/STP、ADR/ADRP、只读系统寄存器（MIDR/MPIDR/ID_AA64*/CTR）、CLI `boot` 子命令 + 指令级 trace。回归：编码对拍 53/53、差分 8/8、单元 failures=0。期间修复 LDP/STP offset imm 遗漏等多处真实缺陷。
- git 历史：`95091ec`(L3.1) → `6d1486e`(LDP/STP/ADR) → `76785bd`(系统寄存器) → `ad66773`(CLI boot/trace)。

## 3. 关键资产与工具
- 项目：`arm-emu/`（git 仓库，每轮请提交）
- 内核镜像：`build/Image`（Debian linux-image-6.1.0-50-arm64）；发现其为 **MZ EFI-stub 复合镜像**（非裸 Image），真实内核入口约在 0x1668D90(stext)，本体经 zstd 压缩（本机无 zstd，可用 Python lzma 处理其中的 xz 流兜底）
- 常用命令：`make check`（编码/差分/单元回归）、`./build/armemu boot build/Image`、`./build/armemu run <elf>`
- 交接记录：`docs/HANDOFF.md`（本文件）与 `build/` 下实测日志

## 4. 进度区（每轮迭代结束时更新，格式：日期 · 事项 · 证据）
- 2026-12-22 · **波37：清 netd 周期死亡、override 根因定性、zygote ≥60s**。
  ① **override 未见效＝跨 treble 边界被拒**（实测+init 反汇编/AOSP 语义）：
  system 服务不可被 `/vendor/etc/init/*.rc` override；w36 仍执行系统
  netd.rc 的 `onrestart :2`。② **本轮 netd 非 exit(1)**：无自身退出/
  SIGILL；其 SIGKILL 在 zygote 死亡后（zygote.rc onrestart restart netd），
  与波34 分支不同。③ **zygote 直接杀手＝SF SIGABRT→onrestart 杀 zygote**
  （波34 已实测）；本波 vendor rc 用 `stop surfaceflinger`（该 init 无
  `disable`）切断，实测 SF 仅 exec 一次。④ **三项 ISA 修复**（EL0 undef→
  SIGILL）：LDR(literal) S/D/Q（0x1C0008E8）、FCVTZS/ZU 标量 FP-lane
  （0x5EA1B801）、SHLL/SHLL2（0x2E213820），均补 test_core 单测。
  ⑤ **zygote 连续常驻**：w37h 107.98→~176.4s（≈68.4s）、w37i
  107.98→~174.5s（≈66.5s），均 ≥60s。⑥ **下一阻塞**：zygote ~175s
  `exit_group(0)`（cyc=9,439,020,121，无新 undef），疑 system_server
  崩溃级联；keystore2/audioserver SIGSEGV 风暴仍在。⑦ **回归**：make
  check/boottest/android_check/stress RC=0（fpvec 1435/1435）、Debian
  serial_sha256=`1a298914…d04f0` 同基线。详见 L4B-STATUS §34。
- 2026-12-21 · **波34：netd/statsd 死因闭环、四项 ISA 修复与 zygote 常驻验证**。
  ① **netd `exit(1)` 根因（实测）**：`CgroupGetControllerPath("cgroup2")`
  失败分支（反汇编 netd `main` `0x59a9c`/`0x59b08–0x59b34`）；运行期 AVC
  拒绝 netd 读 `/dev/cgroup_info/cgroup.rc`（`/dev` tmpfs 误标 `device:s0`）。
  自建 vendor CIL 放行后 netd 越过该分支（runFix3 无 denial/退出）。
  ② **statsd `exit(1)` 根因（实测）**：linker 搜索 `/system/lib64`、
  `/odm/lib64`、`/vendor/lib64` 找不到 `libstatssocket.so`；vendor 加
  `/vendor/lib64/libstatssocket.so -> /apex/com.android.os.statsd/lib64/...`
  后不再退出。
  ③ **netd SIGILL（实测）**：补 LD2/3/4·ST2/3/4 后变址
  （`ld2 .2d post #32`=netd+0x74488）与 SCVTF(FP-lane)
  （`scvtf d1,d1`=libnetdutils+0x1b138）。
  ④ **surfaceflinger/zygote SIGILL（实测）**：补 FMOV 向量立即数
  （`.2s/.4s/.2d`）与标量 FMADD/FMSUB/FNMADD/FNMSUB。
  ⑤ **回归**：make check/boottest/android_check/stress RC=0
  （asm 52/52、fpvec **1316→1435**）、Debian 归一化串口一致。
  zygote 稳定性见 L4B-STATUS §31.6（最终长跑）。
- 2026-12-21 · **波32：mem_write 区间 watchpoint + freelist 污染写入者抓捕**。
  ① **工具（实测）**：`core/arm64.c` 新增 env 门控写点监视器——VA/PA 区间
  （起止/掩码、最多 4 段）、PC/EL/宽度/数据/cycle 环形记录、异常值过滤、
  值匹配触发、停止时寄存器+指令+内存第一现场、二进制环形 dump；单测 3 组。
  ② **runF 决定性复现（实测）**：w31g 配置与 `runF.tee` 逐字节一致；抓到
  fatal 写点 `cyc=4,090,167,241 pc=0xffffffc0082dbe90`（`str x22,[x23,#8]`，
  release_pages 内联 list_add），store 语义与 VA→PA 翻译均正确 → 上游
  page/LRU 生命周期不一致，非①译码/②落页。
  ③ **runB 首写抓到（实测）**：`ARMEMU_ABORT_NOTE` 先解析
  `cpu_slab=ffffff801fdc6080`，watchpoint 抓到 `stxp w9,x25,x3,[x4]`
  （`kmem_cache_alloc+0x150`，pc=ffffffc00835c714）发布坏 freelist
  `0x68265a3b7d1db016`；旧 object `x24=ffffff800494b3f0` 合法，其 +0x48
  槽内容为该槽自身地址（VMA anon_vma_chain 自链形态）。
  ④ **修复两个真实语义缺陷（实测+单测）**：本地独占监视器
  （LDXP/STXP/LDXR/STXR 旧实现恒成功；现按 ARM 本地监视器语义，异常/ERET/
  同址存储清除，默认开）＋ bit23=1 的 LDAR/STLR 族不再误落独占分支
  （否则 stlrb 被跳过→早期 boot 死锁，已修）。
  ⑤ **推进（实测）**：runGfix（w31g，--max 9e9）连续运行 guest **165.3s /
  8,999,855,122 步**、runGfix2 到 **126.1s / 7.0e9 步**，两轮
  `Oops|kernel BUG` 计数均 **0**（历史同配置死于 74.9s/112.5s）；
  zygote 107.9s/140.4s 两次启动，随后约每 5–10s
  running/restarting（crash buffer 转储），无内核 panic——死因由内核
  元数据损坏转为 userspace 服务重启类。因存在轮次间非确定性，独占监视器
  修复的因果性仍需更多复核（runB8 亦越过 46.2s 无 Oops）。
  **zygote 仍未常驻**。
  回归全绿（make check/boottest/android_check/stress RC=0，asm 52/52、
  fpvec 1316/1316；Debian 归一化 239/239 行一致）。详见 L4B-STATUS §29。
- 2026-12-20 · **波31：消除 32 位 zygote 依赖 + zygote 退出定性**。
  ① **32 位消除（实测）**：`ro.zygote=zygote64` + **分区级**
  `ro.vendor.product.cpu.abilist32=（空）/…64=arm64-v8a`；全局
  `ro.product.cpu.abilist*` 直写被 SELinux 拒（`build/w31/runB.log`
  L273–278），分区级属性无拒绝并被 init 合成。runE 实测
  `ARMEMU_PROP z=zygote64 al=[arm64-v8a] al32=[U] al64=[arm64-v8a]`，
  全量串口 `app_process32`/`zygote_secondary` 计数为 0。
  ② **zygote 死因定性（实测）**：内核 SLUB/maple 元数据损坏 → Oops。
  runG pid207（comm=`app_process64`）在 munmap→mas_preallocate→
  `kmem_cache_alloc_bulk+0xcc` 读非规范 freelist `0x00262aa62bf8beaf`
  → `Kernel panic`（`build/w31/runG.tee` L599–645）。与 §22.5 未结污染
  同源；根因未定。`oops=warn`/减载（disable_gl_preload、usejit=false）
  均不能规避（runD/runH）。**常驻未达成**。
  ③ **顺带修复的真实缺陷**：AdvSIMD CMGT/CMGE 寄存器版缺失（EL0 undef，
  `cmgt v0.2d=0x4EE33400`，runD.err 7 次）；CMHI/CMGT/CMTST `.2d` 掩码
  `1ull<<64` UB 致结果恒 0。补 `test_simd_cmgt_w31`（5 项）。
  ④ **诊断设施**：`ARMEMU_EXIT_RING` 环形 syscall + app_process 窗口
  dump、EL0 undef 第一现场、`boot_android_run.py --tee`、vendor CIL 允许
  init exec logcat（环境旁路）。
  ⑤ **回归**：make check/boottest/android_check/stress RC=0（asm 52/52、
  fpvec 1316/1316、memguard 0）；Debian `--jit 0 --max 2e9` rc=0 err=0、
  serial_sha256 与基线同 hash、归一化 239/240。详见 L4B-STATUS §28。
- 2026-12-19 · **波25：清除 ueventd spurious-fault 活锁（模拟器 AT/PAR 缺失）**。
  ① **第一现场**：`build/w25-fault.err` L17-L19——`cyc=2175029097 ec=25(FSC=0x04)
  far=fffead242fcb8bbf elr=ffffffc00835e498(kmem_cache_alloc_bulk+0xcc) esr=96000004`，
  故障指令 `ldr x10,[x10]`，`x10=sign_extend_56(cpu_slab->freelist)+0x80`，
  freelist 值 `0xdcfead242fcb8b3f`；调用链 `mas_alloc_nodes←…←mmap`。
  ② **根因**：`AT` 被当 nop、`PAR_EL1` 未注册恒 0；内核 v6.1
  `is_spurious_el1_translation_fault()` 判 `!(par&F)` 恒真 → WARN 后 return 重放。
  ③ **修复**：`core/arm64.c` 注册 PAR_EL1 + 新增 `at_stage1()`（stage1 变体，
  写 PAR=PA 或 `1|DFSC<<1`）；ABI `emu64_par_el1()`；单测 `test_w25_at_par_spurious`
  15 项（含非规范/EPD/重复 fault）。
  ④ **推进**：修后 Android 不再出现 "Ignoring spurious"，内核走真实 Oops
  （`build/w25-android-run.log` L284/L295/L300），但 `panic_on_oops=1` 停机（L333）。
  ⑤ **越过 panic 的推进**：`oops=warn`（vendor_boot DTB bootargs，未改 system.img）
  下系统推进到 42.8s（ueventd/apexd 运行），随后 init EL0 遇
  `fcsel d8,d1,d0,lt`（`build/w25-sigill.err` #1）→ SIGILL → "Attempted to kill
  init"。**波26 阻塞＝FCSEL 未实现**；上游 SLUB freelist 污染该轮未复现（写入者
  仍未捕获）；vdb 根未打标签仍在。
  ⑥ **回归**：make check/boottest/android_check/stress RC=0（asm 51/51、fpvec 941/941、
  enc 53/53）；Debian `--jit 0 --max 2e9` rc=1 err=0、raw sha 与归一化串口均一致
  （`build/w25-debian-run2.log`/`compare2.txt`）。详见 L4B-STATUS §22。
- 2026-12-18 · **波23：清除 init 读 /dev/null 的 AVC 拒绝（根因修复）+ 补波22 遗漏回归**。
  ① **根因**：内核 `CONFIG_DEVTMPFS=n` → init 挂 tmpfs 于 `/dev`+mknod `/dev/null`
  （ramdisk init 二进制字符串实测）；plat fsuse trans 使节点 label=`tmpfs:s0`
  （`null_device` 仅 restorecon 生效）；plat 未给 kernel→tmpfs chr_file read/open。
  scontext=kernel domain 属第一阶段正常。证据 `build/w23-plat_sepolicy.cil`（fsuse L69-70、
  allow L13127/L23423）、`build/android/kconfig.txt`、`build/w23-plat_file_contexts.txt` L397。
  ② **修复**：`tools/android/make_vendor_img.py::VENDOR_CIL` 增
  `(allow kernel tmpfs ...)`；重建 `build/android/vendor.img`（sha256 7b0aa199…19cac6）；
  不改 GSI system.img、未用 permissive。
  ③ **推进**：AVC 消失，init 越过 enforcing=1；新阻塞 SIGILL exitcode=0x4
  （`build/w23-android-full.log` L265-266，cyc 1.2e10，wall 5237.97s；现场
  `build/w23-sigill{4,5}.err`：ELR=0x7ff2b87280、panic 时 TTBR0 对 ELR/FAR 表项为 0；
  探针未捕获模拟器 undef 注入）。位置＝SELinux 加载完成后的 init 早期用户态。
  ④ **回归**：make check/diff/boottest/android_check/stress RC=0（asm 51/51、
  fpvec 941/941、enc 53/53）；Debian `--jit 0 --max 2e9` rc=1 err=0、归一化串口
  239/239 一致（`build/w23-debian-{regress.log,compare.txt}`）。
  ⑤ **欠账**：kernel 域对 tmpfs 权限放宽（模拟器环境）；SIGILL 待下波信号路径取证。
- 2026-12-17 · **波17：virtio-blk 设备 + Android /system 挂载**。
  ① **设备**：`core/virtio.c` transport 泛化（dev_id/num_queues/config_len），新增 blk（槽1 `0x0A00_0200`，IRQ49）：REQ_READ(0)/WRITE(1)/FLUSH(4)，config=capacity u64/size_max/seg_max/blk_size，后端宿主 raw image（pread/pwrite）；CLI `--disk`，machine `blk.*` dbg/`armemu_machine_blk_attach`。修复 config 按访问宽度小端拼装（真核 `invalid block size: 0x0` 根因）。单测 25 项全过（`tests/test_virtio.c::test_virtio_blk_read_write`）。
  ② **Android**：DT `--fstab-entry` + ramdisk 追加 fstab（`tools/android/add_fstab.py`/`ramdisk.py::cpio_flatten`，修复 cpio_pack 110B 对齐缺陷与字符设备重建问题）→ GSI `[vda] 4023080×512B`、`EXT4-fs (vda): mounted filesystem without journal.`；波16 fatal `Failed to mount required partitions early` 消失。日志 `build/w17-android-full.log`（rc=-1 err=3 cycles=469,526,259 fault_addr=0x55557f60d8）。
  ③ **Debian 真核**：`virtio_mmio rc=0`、`[vda] 16384×512B`（8MiB 测试盘）、`/proc/partitions` `254:0`、mknod 后 `dd` **WRITE-READ CONSISTENCY PASS + RESTORE PASS**；镜像 sha 前后一致（`build/w17-debian-blk.log`）。
  ④ **下一阻塞**：`__arch_clear_user` 遍历失败 → 恒等回落 VA 当 PA → fatal MEM_FAULT；EL1 注入中止的尝试导致 init 早期 Oops/SIGILL，已回退（L4B-STATUS §14.5），留待专项。
  ⑤ **回归**：make check/diff/boottest/android_check/stress 全 RC=0（asm 51/51、fpvec 842/842、enc 53/53、memguard/fdt PASS）；Debian 无盘基线 `boot_run.py --max 2e9` serial_sha256 逐字节一致（`build/w17-final-regress.log`、`build/w17-debian-stock.log`）。
- 2026-12-17 · **波16：清除 init 第一阶段 SIGSEGV——IRQ/FIQ 进入 ELR/SPSR 银行错误**。
  ① **根因（实证闭环）**：EL0 用户态来 IRQ 时 `take_exception()` 按**来源 EL** 写
  `elr_el[0]/spsr_el[0]`；内核在 EL1 执行 `eret` 读 `elr_el[1]/spsr_el[1]`，拿到上一次
  同步异常残留的陈旧 ELR，落回用户指令中段。现场：fatal memset 实参正常
  （`x0=0x020007de6ff5540, x2=0x40`），但 cyc=415,952,799 的 `eret` 目标为陈旧
  `0x4a9cc8`（init!memset 中段，跳过 `x3=x0&~0xf`，`x3` 残留 0x10）→ `stp [x3,#0x20]=0x20`
  → far=0x20 SIGSEGV。排除 TBI/tagged pointer、页表遍历、权限与长度污染（地址变换域不含顶字节，add 计算正确）。
  ② **修复**：`core/arm64.c::take_exception` 写目标 EL1 银行；双向单测
  `tests/test_core.c::test_irq_eret_bank_w16`（8 项），修复前负向对照 8 项全 FAIL。
  ③ **推进**：SIGSEGV 消失；顺带补两个真实 SIMD 缺口——AdvSIMD 逻辑 3-same ORR/EOR/ORN
  （旧 AND/BIC 掩码忽略 bit29(U)，会把 EOR 误判为 AND）与 ADDP 标量 `addp Dd,Vn.2d`；
  init 越过 `std::__murmur2_or_cityhash` 的两次 SIGILL，完成 virtio_blk/console/dma_buf/mmio
  模块加载并到达 FirstStageMount。
  ④ **下一阻塞（环境缺口，非模拟器缺陷）**：`FirstStageMain` LOG(FATAL)
  **`"Failed to mount required partitions early ..."`** → `InitAborter` → `abort()`
  → InitFatalReboot → `reboot(...,RESTART2,"bootloader")`（消息与 fp 回溯实测：
  `build/w16-abort4.err`）。根因：DTB 声明 virtio-blk@0xa000200/virtio-console@0xa000400，
  机器模型仅实现 net 槽 @0xa000000；generic ramdisk 无 fstab//system/bin/init。下一波建议
  实现 virtio-blk MMIO 槽或构建可挂载的 initramfs/system 方案。
  ⑤ **回归**：make cli/check/diff/boottest/android_check/stress 全 RC=0（单元 failures=0，含
  test_irq_eret_bank_w16 8 项 + test_simd_logical_w16 7 项；asm 51/51、fpvec 842/842）；
  Debian 真核 `--max 2e9` rc=1 err=0、serial_sha256 与修复前逐字节一致、5 条
  L4-REAL-USERLAND（`build/w16-debian-regress.log`）。
  证据：`build/w16-fatal*.err`、`build/w16-reboot*.err`、`build/w16-android-serial.txt`、`build/w16r-*.log`。
- 2026-12-17 · **波13：ACK `__rmqueue_pcplist` UBSan trap 收口——三个模拟器语义缺陷**。
  ① **定性（推翻"误报"假设）**：`brk #0x5512` = clang `-fsanitize=bounds -fsanitize-trap` 编码（本机对照实验），内核确实越界；根因是模拟器把内核带到越界路径。原阻塞 pc=`__rmqueue_pcplist+0xef8`（反汇编 `build/w13-disasm-rmqueue-real.txt`，VA→Image 偏移 `va-0xffffffc008000000`）。
  ② **缺陷1（BFM/BFXIL 连续位域）**：`bfxil w11,w9,#14,#1` 旧实现 `(src>>imr)&((1<<(ims+1))-1)` 放到 bit0；正确 `dst[imms:immr]=src[width-1:0]`。现场 `calculate_sizes` 期望 allocflags=0x40010、实测 0x40018（多 __GFP_MOVABLE）；gfp_migratetype()（本镜像 include/linux/gfp.h 按位打包）映射成 MIGRATE_HIGHATOMIC(3) → fallbacks 行 {0,0,0} → bounds trap。修复后新_slab gfp=0x12010、mt=2。
  ③ **缺陷2（CLIDR_EL1 默认值含保留 ctype）**：0x01000025 的 ctype1=0b101 为 ARM 保留（分离 I/D 应为 0b011），`populate_cache_leaves` 写出 leaf->type=5，`detect_cache_attributes` 索引 `cache_type_info[]`（3 项）触发 bounds trap。改默认值 0x01000023。
  ④ **缺陷3（逻辑立即数 Rd=31=SP）**：clang 栈重对齐 `and sp,x9,#~0x1f`；旧实现按 XZR 丢弃写回 → `smp_call_function_single` SP 不下移、callee 帧覆盖上层已存 x29 → `__stack_chk_fail` panic（现场 frame-canary 槽写入者定位，`build/w13-smpframe.log`）。修复 AND/ORR/EOR Rd=31 写 SP，ANDS/TST 仍 XZR。
  ⑤ **推进**：修复后探针 4e8 步 `[run rc=1 err=0 pc=ffffffc0082c3ea8]`（trace_rcu_dyntick）；CLI `--max 1.2e9` rc=1 err=0，终止 PC=`log_write_mmio+4`（无陷阱/无 panic），串口可见末行 `sched_clock: 32 bits at 24MHz...`（其后长段静默）。证据 `build/w13-aftersp2.log`、`build/w13-final-boot.log`。
  ⑥ **单测/回归**：`tests/test_core.c::test_bfm_bfxil`、`test_logical_sp`（双向）+ CLIDR 期望更新，failures=0（`build/w13-test-core4.log`）；`make check` RC=0（`build/w13-make-check.log`），boottest/stress/Debian 真核复跑见 `build/w13-{boottest,stress,debian}.log`。
  ⑦ **下一阻塞**：1.2e9 预算内未再遇阻塞；最深执行点 `log_write_mmio+4`。下轮需 ≥2e9 预算继续观测 timekeeping/RCU/Timer 校准之后的首个卡点。
- 2026-12-17 · **波10：virtio-net 设备 + 宿主用户态后端（D1 网络环）**。
  ① **transport（`core/virtio.{h,c}`）**：按 `include/uapi/linux/virtio_mmio.h` 实现 modern(v2) net 槽最小寄存器组（QueueSel/NumMax=256/Num/Ready、Desc=0x080、Avail=0x090、Used=0x0A0、Notify、ISR 读清/ACK、Status、ConfigGeneration、Config）。特征 `VIRTIO_NET_F_MAC(bit5)`+`STATUS(bit16)`+`VIRTIO_F_VERSION_1(bit32)`；FEATURES_OK 校验子集，失败清位并置 FAILED；复位清队列/协商/待注入帧。RX/TX 描述符链拼接，used ring 回写（TX len=0、RX len=写入字节），ISR bit0→GIC48 电平注入。**两处真核纠偏**：MAC 位为 5 而非 0（bit0=CSUM，误发破坏校验和语义）；VERSION_1 下净荷前缀是 12B `virtio_net_hdr_v1`（反汇编 `virtnet_probe` 证实由 features 选择），非 10B。blk/console 槽仍占位（未注册 MMIO，真核报 Wrong magic value，不误触发）。
  ② **后端（`core/virtio_net.c`）**：进程内用户态 NIC/NAT（对宿主仅普通 UDP/TCP socket；无 root/TAP/raw，等价设计 D 的用户态实现）。ARP 代理、ICMP echo 代答（gw）、UDP NAT（32 流）、TCP 中继（出站 + 入站 listen，16 会话；guest 侧最小 TCP 状态机自分配 ISN、双向字节泵）。约定发往 gw `10.0.2.2` 的流量重定向到宿主 loopback；`listen_port` 默认关。开关经 `armemu_machine_cfg` / `virtio_net_cfg`，dbg `net.*`/`netbe.*`。
  ③ **真核实测**：`sh tools/net-demo.sh`（Debian 6.1.0-50 + 自带 virtio 模块，去签名 virtio_net.ko 规避 ENOKEY）。串口 `W10-NET: UDP: recv n=25`（宿主 `build/w10-udp.log` `RX b'w10-udp-ping'`）、`TCP: connect 10.0.2.2:8080 OK`、`TCP: recv n=132`（宿主 `build/w10-http.log` `127.0.0.1 /`，响应全文含 `HELLO-FROM-HOST w10`）、`done`；日志 `build/w10-boot-net.log`。guest busybox sleep/ping/wget 命中模拟器既有 FP/SIMD 缺口 SIGILL，故真核数据面用裸 syscall 程序 `tools/init-net.S`；ICMP/ARP 双向另由单测覆盖。
  ④ **单测**：`tests/test_virtio.c`（入 `make check`）：寄存器/config/协商正反/TX→后端与 used ring/IRQ48/RX 投递与载荷/未用槽占位/ARP/ICMP/UDP 本地环回/TCP 出站环回，failures=0（`build/w10-test-virtio.log`）。
  ⑤ **顺带修复**：GICC PMR 过滤方向反向（原 `priority < pmr` 跳过）导致真核 SPI 中断全部被屏蔽——virtio RX 已投递但 guest 永不读 ISR；改为 `> pmr` 才屏蔽。`tools/programs/timer_irq.asm` 旧 SP804 基址修正为 `0x0A00_4000`。`tools/difftest.py` shim 源列表补 `virtio*.c`。
  ⑥ **回归**：`make check` RC=0（单元 failures=0；差分 asm 51/51、fpvec 842/842；编码/fdt_check/memguard 全绿，`build/w10-check.log`、`build/w10-diff.log`）；`make boottest` RC=0（`build/w10-boottest.log`）。
  ⑦ **未完成/风险**：adb over TCP 未验（需 guest adbd/Bionic；当前 guest 为 Debian busybox，入站 listen 状态机已实现但默认关）；外部出网 ICMP/DNS/DHCP/分片/广播不支持，外部 IP 回程靠宿主 socket 五元组而非源 IP 改写；GICD_TYPER 改真实线数会触发独立内核早期崩溃（PID1 SIGSEGV，未定位，暂维持旧值；PMR 修复后 SPI 中断已正常）。
- 2026-12-16 · **波9：设备模型 M9 基础改造收口（DEV-01/03/05；D0 headless）**。
  ① **起点审查（半成品原状）**：工作区有上一轮 14 文件未提交改动（+873/−92），从未编译验证。首次 `make check` 超时，定位到三处真实缺陷并已修复：(a) `tools/fdt_check.py::_mini_dtb()` 的路径栈 `cur` 只初始化不 append，遇到任何非根节点死循环（卡死在反向用例构造）；(b) `tests/test_memguard.c` 多 memory 反向用例 memsz 写成 `0x63FFFFFFFF`（=252GiB−1，永远高于 RAM 顶，永不触发拒绝），应为 `0x6400_0000−1`；(c) 正向 PASS 打印漏 `%` 参数。另将 `boot.c::armemu_dtb_ram_range/ram_top` 的单个 `in_memory` 标志改为按节点深度的精确栈（原实现离开 memory 节点后残留 true）。
  ② **DEV-01（SP804 迁址）**：t0/t1 迁至 `0x0A00_4000`/`+0x100`，DTB `timer@0a004000` reg=0x1000、IRQ 仍 SPI4/SPI5→全局 36/37；UART `0x0900_0000`(SPI1→33) 与 GICD/GICC 未动。新增 `armemu_machine_map_ok()`（六段 MMIO 两两不重叠 + 反向重叠用例）；真核日志 `clocksource: arm,sp804: mask...` 证明迁址后被正常探测。测试 `tests/test_core.c::test_sp804_fb_m9`（LOAD/CTRL 写生效）。
  ③ **DEV-03（DRAM 1GiB）**：契约四点统一——`ARMEMU_DRAM_MB` 默认 1024、`Makefile BOOT_MEM_MB ?= 1024`、`mkdtb.py --mem-mb` 默认 1024、CLI/boot_run 后备 `PHYS_BASE+1GiB+64MiB=0x8400_0000`；`boot.c` 守卫改多 memory 最大顶 `armemu_dtb_ram_top()`（无 memory 节点返回 −1）。后备改 `mmap(MAP_PRIVATE|MAP_ANONYMOUS|MAP_NORESERVE)` 惰性分配。实测：真核 `NUMA: Faking a node at [mem 0x0000000040000000-0x000000007fffffff]`、`Memory: 97312K/1048576K available`；`build/_w9_lazy_rss.log`：2112MiB 后备分配后 RSS 不变，触碰 32MiB 后 RSS≈43MB。
  ④ **DEV-05（DTB 扩展 + fb 骨架）**：`mkdtb.py` 新增 `--sp804-base/--cma-size/--dma-buf-heap/--mem-node/--disable-virtio/--disable-fb`，默认输出 reserved-memory（CMA+dma-buf）、virtio-mmio slot0/1/2 @`0x0A00_0000/0200/0400`（reg 0x200、hwirq=SPI16+n→全局 48/49/50、`dma-coherent`）、framebuffer 节点、SP804 迁址；生成期断言地址冲突，保持手写 FDT 不依赖 dtc。`fdt_check.py` 扩为树解析 + 语义断言（正向 20 节点；反向 3 例：未对齐、reserved-memory 缺 #address-cells、virtio reg≠0x200）。fb 寄存器骨架在 `core/machine.c`（窗 `0x0A00_5000` 大小 `0x40`：MAGIC/VERSION/WIDTH/HEIGHT/FORMAT 只读、PANESTART 读写、VSYNC 计数、STATUS W1C），双向单测覆盖。**DTB 实测修正（重要）**：simple-framebuffer/simpledrm 要求显式 `stride` 且 format 名须 `x8r8g8b8`（`XR24` 报 Invalid format value）；`simplefb` 只取 `reg[0]` 当显存，故扫描区拆为独立 `simple-framebuffer@<scan>` 节点；扫描区由原设计 `0x6F00_0000` 下移 **`0x5F00_0000`** 并作为 `no-map` reserved-memory（原值落入 CMA `0x6000_0000..0x6FFF_FFFF` 会 OVERLAP DETECTED；且不 no-map 会与 System RAM iomem 冲突 `cannot reserve video memory`）。实测 `simple-framebuffer 5f000000.simple-framebuffer: fb0: simplefb registered!`（1280x720x32）。
  ⑤ **验收（硬性全过）**：`make check` RC=0（单元 failures=0；差分 asm **51/51**、fpvec **842/842**；编码 53/53；fdt_check 正向 20 节点 + 反向 3 例 PASS；memguard failures=0）——`build/_w9_check_final.log`；`make boottest` RC=0（BOOTTEST PASS + PARSE-ONLY PASS）——`build/_w9_boottest_final.log`；`tools/stress.py` RC=0 **4/4 PASS**——`build/_w9_stress_final.log`；真实 `build/Image` 3e9 引导 JIT 关/开归一化串口逐字节一致（sha `b8947aad…`，serial 均 15267B/241 行），cycles 差 75（异步 IRQ 采样点），端到端 **1.08×**（399.6s vs 367.7s）——`build/w9-boot-{off,jit}.log`、`build/_w9_boot_diff_summary.log`。串口/定时器未回退：`clocksource: arm,sp804`、`ttyAMA0 ... PL011` 均正常。
  ⑥ **顺带一致性修复**：`difftest.py`/`bench.py` 默认 `BOOT_MEM_MB` 64→1024；`Makefile` 的 `diff/check` recipe 透传 `BOOT_MEM_MB`；`fdt_check.py` 改为自生成临时 DTB（不再依赖 `build/board.dtb` 时效）并可随环境变量校验；`cli/main.go` gofmt。
  ⑦ **未完成/风险（明确标注）**：virtio-mmio 设备模型与用户态 NIC 后端 **占位未实现**（仅 DT 声明）；fb 的 IRQ/vblank 定时/双缓冲切换时序/宿主 dump 子命令未实现（simpledrm 已能注册 fb0，但无合成内容验证）；CMA+dma-buf 两个 256MiB 预留池使 `Memory available` 仅 ~95MiB，Android 场景偏紧（可经 `--cma-size`/`--dma-buf-heap` 调整）；`tools/mkdtb.py` 的 dma-buf/CMA 地址与 fb 扫描区（`0x5F00_0000`）为实现选定值，如需变更必须同步本文件与 devices.md §0.1。
- 2026-12-14 · **波8：L4a 收尾——残余 SIGSEGV 清零；根因=ADD/SUB 扩展寄存器形式 S=1 时 Rn=SP 误取 XZR**。
  ① **定性（先纠计数口径）**：wave4b 日志中 grep 到的「4 次 Segmentation fault」是同一串口在 JSON 摘要与解码正文各存一份导致的重复计数，**真实唯一事件=2 次**。新增 `tools/diag_w8.c`（无上限 EL0 事件捕获 + `kern_probe` 锚 `arm64_force_sig_fault`/`force_sig_fault`/`do_bad`）实测：两次均为 `signo=11, code=1(SEGV_MAPERR), addr=far=sp+0x400`，ELR=`0x4cba6c`（busybox printf 辅助函数 `str xzr,[sp,#0x400]`），EC=0x24 / FSC=5 / WnR=1；第一次 x0=0xfffffffff200、第二次 0xfffffffff3e0，lastEL0elr=4cba6c（`build/w8-diag-kern.log`）。即 EL0 数据翻译故障被内核转成 SIGSEGV，非权限/堆破坏类。
  ② **根因链**：定点跟踪 `tools/diag_w8b.c` 实测 printf 入口 sp=0xfffffffff7b0 → prologue 后 0xfffffffff200，而 `cmp sp,x0`（编码 0xEB2063FF）后 `b.eq` 不命中，sp 每轮 `sub sp,sp,#0x10,lsl#12` 降 0x10000，直到撞 RLIMIT_STACK 才由内核发 SIGSEGV。该 `cmp` 是**扩展寄存器形式**（bit21=1，UXTX #0）：ARM 语义 Rn=31 恒为 SP，S=1 只决定 Rd=31→XZR 与置标志；`core/arm64.c` DISP_19 的基址条件 `(s || !ext)` 却把 S=1 的扩展形式也按 XZR 读 0 → 比较算成 `0 - x0`，Z 永假 → 探测循环死走 64KB 级栈探孔。移位寄存器形式（bit21=0）Rn=31=XZR 语义不变。
  ③ **修复 + 双向单测**：DISP_19 基址改为 `a = (ext && rn == 31) ? base_r(rn) : rd_r(rn)`，注释写明形式区分。`tests/test_core.c::test_sub_sp_ext` 覆盖：扩展形式 `cmp sp,x1` 相等 → Z=1,C=1 且 b.eq 命中；不等 → Z=0,C=1 且 b.eq 不命中；`subs x2,sp,x1` 结果=SP−x1 且 SP 不被写；`cmn sp,x1` 绕回 −1+1=0 → Z=1,C=1（若误取 XZR 则 0+1=1，锐对照）；`adds x2,sp,x1` 正向结果。编码经 clang 对拍：0xEB2163FF/0xEB2163E2/0xAB2163FF/0xAB2163E2。
  ④ **真机验证**：`python3 tools/boot_run.py --jit {0,1} --max 3000000000`（`build/w8-boot-off.log` / `build/w8-boot-jit.log`）：**SIGSEGV 计数 0**；`uname` 首次输出 `aarch64`，`ps` 首次输出 `PID   USER     COMMAND` 表头；与 wave7c 归一化 diff 仅两处替换：`Segmentation fault`→`aarch64`、`Segmentation fault`→`PID USER COMMAND`（`build/w8-vs-wave7c.diff.txt`）。JIT 关/开归一化串口逐字节一致（sha 相同），rc=1（预算耗尽非崩溃）；off 394.3s/7.61M insn/s，on 365.1s/8.22M insn/s。诊断复跑 `build/w8-diag-kern-fixed.log`：sigmsg=0、arm64_force_sig_fault 零命中，da 377→125、ev 617→383（栈探故障消失）。
  ⑤ **回归**：`make check` RC=0（单元 failures=0、差分 51/51、fpvec 842/842、编码 53/53、fdt_check/memguard 全绿）；`make boottest` RC=0（BOOTTEST PASS + PARSE-ONLY PASS）；`tools/stress.py` RC=0（4/4 PASS，含 SMC 自修改/异常注入）；`boot_diff.py` 关/开 RC=0。日志 `build/w8-make-check.log`、`build/w8-boottest.log`、`build/w8-stress.log`。
  ⑥ **剩余/风险**：命令序列已全通，但 `/init` 脚本正常结束 → PID1 退出触发 `Kernel panic - not syncing: Attempted to kill init! exitcode=0x0`（PID1 不可退出语义，**非故障**；PLAN-NEXT L4A-03「无 panic」未达成）。下轮建议：init 脚本末尾挂 `while :; do sleep 1; done`（或实现重启/applet exit 语义），并把 `tools/diag_w8*.c` 作为可复用取证探针入库。
- 2026-12-14 · **波7d：让 JIT 在 MMU/真实内核路径下生效（VA→PA）**。
  ① **取指**：`jit_fetch_pa()` 在 `SCTLR.M=1` 时走真实 `mmu_walk_core()`（4K granule、4 级、TTBR0/TTBR1 按 VA[63:48]、EL 域与权限同解释器）逐条解析 PA，任一条不保守可取即收块回退；遍历经过的页表页 PA 记入 `ptbits`、代码物理页记入 `pbits`，写命中即失效；TB 键带 `key0=TTBR0`/`key1=TTBR1^SCTLR.M`，映射切换旧块直接不命中。
  ② **映射变更失效**：写页表/代码页、TTBR/SCTLR/TCR 实际变化先置 `dirty` 并复位全部直链槽到 `ret_tramp` + 自增 `jit_seq`，调度器取指前合并整体 flush 一次（避免逐写抖动，同时阻断过期 host 链继续执行）；维护指令精确化——TLBI/DC/AT 不失效、IC IALLU/IALLUIS 全失效、IVAU 仅命中 pbits 才失效；容量回收防任务切换键漂移占满；修复代码缓冲写满时分支桩 rel32 回写越界（曾致运行期 SIGSEGV/堆破坏）。
  ③ **真实 boot**：`python3 tools/boot_run.py --jit {0,1} --max 3000000000 --out build/wave7d-boot-{off,jit}-3e9-final.log` + `tools/boot_diff.py`。关 395.25s / 7.59M insn/s，开 368.89s / 8.13M（同轮 **1.07×**）；lookups 2323.5M / hits **912.47M**（覆盖 39.3%）/ translations 1.39M；rc=1（预算耗尽非崩溃）、终止 PC 差 8B（IRQ 采样点），串口 14392B 归一化 sha256 一致。对照波7c：hits 420→912.47M、端到端 0.97×→1.07×。500M 复测 hits 92.96M/269.9M、归一化一致。
  ④ **回归**：`make check` RC=0（asm 51/51、fpvec 842/842、enc 53/53、memguard failures=0）、`make boottest` RC=0、`tools/stress.py` RC=0 4/4 PASS（SMC 自修改/cache storm 逐拍等价）；默认 JIT 关行为不变。日志 `build/wave7d-check-final2.log`、`build/wave7d-boottest-final2.log`、`build/wave7d-stress-final2.log`、`build/wave7d-boot-*-final.*`。
  ⑤ **未完成/风险**：SMC 仍是全局 flush（4096 次维护风暴仍会抖动）；ERET 仍取当前 EL bank；页粒度失效未做；JIT 覆盖 39.3%，其余回退解释器。设计见 `docs/design/jit.md` §6.6。
- 2026-12-14 · **波7c：JIT 长跑稳定性 + SMC/异常压力 + 真实 boot 端到端验收（M10 可靠性收口）**。
  ① **工具**（新增，均可复现）：`tools/stress.py`（ctypes 载 `build/libarmemu.so`，分块 lockstep，快照含 pc/sp/el/daif/nzcv/err/cycles/x0..x30/内存 sha256/marker，首差定位）、`tools/boot_run.py`（复刻 CLI boot 调用序列，采 `_cycles`/墙钟/jit stats）、`tools/boot_diff.py`（内核时间戳 `[ ts]` 归一化后串口 diff）；用例 `tools/stress/{smc_selfmod,smc_cache_storm,exc_undef_el0,exc_async,long_mix}.asm`。
  ② **SMC/缓存维护压力**：自改写代码页后立即执行（8 次，写前 IVAU/CIVAC/TLBI、写后 CVAU/AT/IALLU/VMALLE1/DSB/ISB）cyc=240/240、输出 OK；4096 次 SMC+维护风暴+三级 `br x10` 回填 cyc=79386/79386、marker0=4096、输出 OK，但 JIT hits/trans=23314（整体 flush）墙钟 0.003s→0.092s（≈0.03×）。语义逐块等价，性能代价暴露全局 flush 短板。
  ③ **异常/信号路径**：EL0 UDF→EL1 注入→ERET 恢复 8 次 cyc=21362/21362、marker0=707/1=8；异步 IRQ 注入 8 次 cyc=616/616；均与 JIT 交织双跑一致。已知限制：解释器 hook 逐条 vs JIT 批量回调，注入点无法逐拍对齐（只断言收敛等价）；JIT+MMU 页错误组合结构性不可达（JIT 需 M=0）；ERET 取当前 EL bank（EL0 反向 ERET 回 EL1h 会读 bank0→pc=0），本波未改核心。
  ④ **长跑**：`long_mix` 3 轮 × 关/开，6 轮 rc=0、cycles 恒 500004013、内存哈希/输出一致；中位 36.8M vs 73.8M insn/s（≈2.0×）；RSS 19.4→37.6MB 后稳定，VmHWM ~39.6MB 无增长。日志 `build/wave7c-long.{log,json}`、压力套件 `build/wave7c-stress.json`。
  ⑤ **真实 boot 端到端**：`python3 tools/boot_run.py --jit {0,1} --max 3000000000 --out build/wave7c-boot-{off,jit}.log`。两轮 cycles 完全相同 2999999541、rc=1（预算耗尽非崩溃）；JIT 关 410.8s/7.30M insn/s vs JIT 开 425.6s/7.05M（≈0.97×）；JIT 全程 lookups 2999995092/hits 420/trans 394（MMU 开后全回退）；串口 14392B/232 行归一化后逐字节一致（sha256 相同），两次独立运行 sha 一致；终止 PC 差 68B（IRQ 采样点）。结论：真实 boot 无可测 JIT 加速 = 覆盖缺口（非回归），突破点 `jit_identity()` VA==PA PTE 快速判定。
  ⑥ **回归**：`make check` RC=0（单元 389 ok/failures=0、差分 51/51、fpvec 842/842、编码 53/53、fdt_check 双向、memguard failures=0）、`make diff` RC=0、`ARMEMU_JIT=1 python3 tools/difftest.py` RC=0（51/51）、`make boottest` RC=0（BOOTTEST PASS + PARSE-ONLY PASS）；日志 `build/wave7c-regress.log`。默认配置（JIT 关）行为不变。
  ⑦ **测试脚手架修复**：`tools/asm.py` imm12 超范围由原静默截断改为 `AsmError`（曾致 `cmp x20,#4096` 编成 `#0`、marker 过但自报 BAD 的假 PASS）；`tools/stress.py` EXPECT 增定期望输出串校验；`smc_cache_storm.asm` 4096 改寄存器比较。
  ⑧ **文档**：`docs/design/jit.md` 新增 §6「稳定性与压力测试」（用例/方法/结论/已知问题与优化建议），原§6 顺延为 §7。
- 2026-12-14 · **波6（JIT-02）块级 TCG：模板发射 + 直接块链接 + SMC 失效（整数子集达成）**。
  ① **实现**（`core/arm64.c`）：PC 键 TB 缓存（1024 直接映射 / 4096 TB 上限）+ 2MB 代码缓冲区（RW↔RX `mprotect` W^X，头部 16..23 永久保留 ret_tramp，翻译从 off=24 起）+ 模板式 x86_64 发射（MOVZ/MOVK/MOVN、ADD/SUB 立即数与 shifted-reg、AND/ORR/EOR/ANDS、CMP/CMN/TST、B/BL/B.cond/CBZ/CBNZ/TBZ/TBNZ/BR/BLR/RET、LDR/STR 无符号偏移 1/2/4/8 字节）+ jump-slot 指针槽直链（堆上 RW 槽，初值 ret_tramp，调度器回填 host+3）+ SMC/IC 失效（写命中已翻译页位图 / IC·TLBI·DC CVAU / emu64_load → 整体 flush）+ 未覆盖指令回退解释器（段中前缀按已退役条数精确交还）+ guest 状态与解释器共用 `emu64` 字段（offsetof 直接寻址，无影子拷贝）。
  ② **预算口径**：per-exit `nret`（分支索引+1 / 顺序整块 count / 故障前缀）累加进 `jit_chain_count`，每出口 `jit_budget-1` 归零回调度器；`i += chain_count` 与解释器同口径；**尾部守卫**（剩余 ≤ CHAIN_BUDGET×INSN_MAX=4096 时切回解释器）保证同一 max_insns 快照与基线一致。
  ③ **关键修复**：je_ld_ctx32 REX.R 仅 r≥8；guest PC/x 寄存器立即数写必须 64 位（原 32 位 C7 残留高半 → MOVZ 语义破坏）；TBZ `bt` 编码 `/4`（ModRM 0xE0）；je_call_abs 补 `sub/add rsp,8` 满足 SysV 对齐；jit_flush 复位 off=24（原 16 覆盖跳板死循环）。
  ④ **性能**（7 轮中位，同机同 runner，编译 `-O1` 与 Makefile 对齐）：紧整数 纯解释 **75.86** → 线程化 **124.63** → **JIT 1218.74 M insn/s**（9.78×/16.06×）；访存 47.87 → 85.30 → **231.18 M**（2.71×/4.83×）。日志 `build/bench-wave6-pure.log`（HEAD=f7086c5 源码构建对照）、`build/bench-wave6-threaded.log`、`build/bench-wave6-jit.log`。
  ⑤ **回归**：`make check` RC=0（单元 **389 ok / failures=0**、差分 51/51、编码 53/53、memguard failures=0，`build/check.log`/`build/test_core.log`）；`make diff` RC=0（默认 51/51）；`ARMEMU_JIT=1 python3 tools/difftest.py` RC=0（**51/51**，`build/diff_jit.log`）；`make boottest` RC=0（BOOTTEST PASS + PARSE-ONLY PASS，`build/boottest_run.log`）；fib CLI 双模式输出逐字节一致（`build/fib_{int,jit}.log`）、test_boot 双模式串口一致（`build/boot_{int,jit}.log`）。
  ⑥ **未完成/风险**：FP/NEON 与系统寄存器访问未翻译（仍回退）；翻译块命中率/链率未单独统计；2MB 代码缓冲容量有限；SMC 首版整体 flush 代价高；Android 实机启动验收未做。详见 `docs/design/jit.md` §3.7/§6，`docs/PLAN-NEXT.md` JIT-02b。
- 2026-12-14 · **波5（JIT 原型 A）度量基线 + 线程化解释达标 + JIT 基础设施骨架**。
  ① **度量口径**：新增 `tools/bench_runner.c`（每轮新建 emu64、只计 `emu64_run` 墙钟 CLOCK_MONOTONIC、CSV+median）与 `tools/bench.py`（编译选项与 Makefile 对齐 `-O1`，经 asm.py 汇编、日志入 build/）；基准程序 `tools/programs/bench_int.asm`（热点 5 条/迭代 ADD×3/SUBS/B.NE ≈2.50e8 条）、`bench_mem.asm`（热点 7 条/迭代含 LDR/STR ≈3.50e8 条）。
  ② **线程化实现**（`core/arm64.c`）：有序 if 链保持不动，链首机械插 `DISP_<i>` 标签、取指后加 `dc_get(insn)` + `goto *disp_labels[cls]`（缓存键仅 insn ⇒ SMC 天然失效；未命中走原链逐条等价）；fld/sext/rd_r/rd_w/base_r/base_w/set_flags/cond_ok/do_shift/dc_* 全改 `always_inline`；MMU 关闭时内联恒等取指；diag 探针改一次性取标志。
  ③ **性能**（多轮中位数）：紧整数 75.59→**131.48** M insn/s（1.74×）；访存 50.07→**88.62** M（1.77×）。同会话交替对照更稳：base int ~79.3 vs new ~136.9（**1.73×**）、mem ~46.5 vs ~90.2（**1.94×**）（负载波动 ±10–15%，以交替为准）。日志：`build/bench-baseline.log`、`build/bench-wave5-final.log`、`build/bench-wave5-interleaved.log`。
  ④ **JIT 基础设施**（声明在 `core/arm64.h`，随 libarmemu.so 导出）：`armemu_codebuf_init`（mmap RW）/emit8/16/32/64/bytes/align/`seal`（mprotect RX + clear_cache）；W^X 安全两步，单测真实执行发射代码验证容器可用，未用 RWX。`armemu_jit_lookup(pc,el,daif,nzcv)` + `emu64_run` 边界调用 + stats；开关 `ARMEMU_JIT` env + `emu64_set_jit()`（默认关，惰性分配，`emu64_free` 释放）。**翻译器未实现**（lookup 恒 NULL）；可选延伸（模板发射 + jump-slot 直链）本波未做，接口已预留。
  ⑤ **回归**：`make check` RC=0（failures=0、差分 **51/51**、编码 53/53、memguard failures=0；日志 `build/wave5-final-check.log`）；`make boottest` RC=0（BOOTTEST PASS + PARSE-ONLY PASS；`build/wave5-final-boot.log`）；`ARMEMU_JIT=1 ./build/test_core` failures=0。默认（JIT 关）串口现象与既有 boot 一致。**注意：差分计数已由历史 49/49 增至 51/51（含新增 bench 程序对拍），非回退。**
  ⑥ **文档/清理**：新增 `docs/design/jit.md`（架构、开关、度量方法、结果、SMC 策略、下一步）；同步 PLAN-NEXT §4.5/§6.5（JIT-01 标达成）、README 状态段。中间脚本 `build/transform_threaded.py`、`build/arm64*.orig/_base/preopt` 等交付前删除。
  ⑦ **下一波（波6/JIT-02）建议**：最小 TCG 模板发射（先整数子集）→ TB 缓存按 (pc,el,daif,nzcv) → jump-slot 直链（同类 key、不跨页）→ SMC 整体 flush（写已翻译页 / IC IALLU·IVAU / DC CVAU / TLBI 触发）或页写保护+SIGSEGV 失效；未覆盖指令回退解释器并精确异常（last_err/longjmp）；目标 ≥300M insn/s。
- 2026-12-13 · **波4b（TD-08）corrupted top size 写入者定位 + sigframe/sigreturn 缺口收口（三处真实模拟器缺陷 D12/D13/D14）**。
  ① **D12 根因链（已证实，证据强度=探针实测）**：新探针 `tools/diag_r50g.c` 用静态符号锚点（`main_arena=0x5f0f90`、`_int_malloc=0x423ba0`、`abort=0x400380`、brk=`0xd6`）捕获 `[TOPSIZE 30] va=0x5fbac8 val=0x6d652d6d7261206e（"n arm-me"）pc=0x400bc8 lr=0x54b040`——破坏写是 glibc `strcpy`（入口 0x400ac0，dst=0x5fbaa0、src=0x5faa50、长 57B）越过 0x30 chunk 覆盖 top chunk 头；上游根因=`cmeq v0.8b,v0.8b,#0`（`0x0E209800`）旧实现先 `memset(Vd,0)` 再读 `Vn`，Rn==Rd 时源被清零、恒判零 → glibc strlen（0x402c80 SIMD 段）把 57B 串算成 **32**，join 函数按 32 分配 → strcpy 溢出。修复=先快照源；实测 `strlen_ret` 0x20→**0x39**。微测 `tools/t_cmeq2.c`。
  ② **D13 sigframe 缺口（已证实）**：信号 round-trip 最小 init（`tools/sig_test.S`）在内核 `do_notify_resume+0x4e0` 执行 `sttr x0,[x2]`（copy_to_user 写用户栈 `0xffffffffec10`）报 MEM_FAULT；`mmu_walk_leaf` 按 `va>>48` 选 TTBR1，而 LDTR/STTR 语义要求始终用 EL0 域 **TTBR0**（AP 亦按 EL0 检查）。修复 root 选择与权限条件，补单测 `test_ldtr_sttr_highva`。
  ③ **D14 applet 长尾（已证实）**：EL0 Undef 捕获（`tools/diag_r50h.c`，改 EL0→EL1 跳变检测；原 pc==vbar+0x400 漏检 take_sync_exception 后向量）实锤 `/bin/busybox` applet exec 两条未实现指令：`and v1.16b,v1.16b,v0.16b`（0x4E201C21）、`bic v4.8h,#0xf0`（0x6F079604）；补齐 AND 寄存器形式与 modified-immediate 的 MOVI/MVNI/ORR/BIC 分流，逐 lane 经 Unicorn(QEMU) 对拍。
  ④ **D15 追加**：修复后 `diag_r50h` 再捕获 `addp v0.16b,v1.16b,v2.16b`（0x4E22BC20）与 `addp v0.4s`（0x4EA2BC20，elr=0x4014f0/0x402d88），已补 pairwise-add 实现 + Unicorn 对拍单测 `test_simd_addp`。
  ⑤ 验证：`make check` RC=0 / failures=0 / 357+ ok、`make diff` 49/49、`make boottest` PASS（`build/wave4b-check-final.log`、`build/wave4b-diff.log`、`build/wave4b-boottest-final.log`）；信号 round-trip `build/wave4b-boot-sig.log` 串口出现 `SIG-HANDLER-RAN`/`5`/`SIG-MAIN-AFTER`/`5` 且 `err=0`（sigframe 落盘+rt_sigreturn+ucontext/fpsimd 保存恢复可用）；busybox 完整脚本运行至末尾 `L4-REAL-USERLAND: /init is running...`（`build/wave4b-boot-busybox-final.log`）。
  ⑥ **剩余长尾（未收敛，转 L4a 下一波）**：D14/D15 后 `Illegal instruction` 归零——`build/diag-r50h-final2.log` 全预算 3.2e9 `undef=0`；`build/wave4b-boot-busybox-final.log` 串口已出现 `uname ... OK`/`child process alive, pid=78`/`parent waited rc=0`/末尾 `L4-REAL-USERLAND: /init is running...`，但仍有 **4 次 `Segmentation fault`**（部分 applet 内部数据中止→SIGSEGV），需下轮用 `diag_r48/diag_r50h` 抓 elr/far/esr 定性（非未实现指令类）。
  ⑦ 已排除：ASLR/brk 基址异常非 corrupted top size 根因（⑩t norandmaps 复现 + 本波 D12 在洁净布局成立）；getrandom -EAGAIN 非 abort 触发者（⑩c 已降级，本波确认）。
- 2026-12-13 · **波4a（L4A-02）EL0 未定义指令→EL1 异常注入 + SError/Debug 骨架**。根因：`core/arm64.c` `step()` default 分支把非法编码设为 `ARMEMU_ERR_ILLEGAL_INSN`，`emu64_run()` 仅对已注入中止续跑、其余一律 `return -1`，内核收不到 undef。修复：新增 `take_sync_exception/take_async_serror/take_debug_exception` 统一现场；EL0 非 BRK 非法编码注入 EC=0x00/IL=1/ISS=编码低25位、ELR=faulting pc、SPSR.M=EL0t、DAIF=0xF、PC=VBAR+0x400；SError pending→EC=0x2F（EL0→+0x580 / EL1→+0x380）；Debug kind→EC 0x30–0x35、向量 +0x400/+0x200、MDSCR_EL1 显式存取；顺带修正原同步中止 IL 误置 bit31→bit25。证据：单测 `tests/test_core.c::test_undef_el0_vector/test_serror_injection/test_debug_injection`，`make check` RC=0 / 349 ok / memguard failures=0（`build/wave4a-check.log`），`make diff` 49/49（`build/wave4a-diff.log`，基线 309 ok、49/49 未回退）。真实内核：最小 `/init`（`tools/undef_test.S`→`build/rootfs-udfinit.cpio.gz`）执行 `udf #0`，Debian 6.1.0-50-arm64 命中 `el0_undef`→`get_signal`，panic exitcode=0x4(SIGILL)（`build/wave4a-boot-udfinit.log`）。busybox 完整 `/init` 路线仍被 r50 malloc 阻塞（`build/wave4a-boot-udf-big.log`，不作本波证据）。详见 `docs/research/exceptions-debug.md`。
- 2026-12-04 · **r50 busybox SIMD 长尾再闭环 3 组（TBL/TBX 表查找、SSHL/USHL 寄存器移位、CMGT/CMGE/CMLT/CMLE #0 零比较族）——init 越过 0x4010a4(TBL)→0x4010a8(SSHL)→0x4010ac(CMLT) 全部停点，el0 推进至 0x401098 读循环（`ldur q0,[x6,#16]`），far 从 0x1a317000 逐页按需分页爬升至 0x1a400000 处内核拒绝继续映射 → SIGSEGV kill-init（exitcode=0xb）**，`L4-REAL-USERLAND` 未达成。
  ① 三组实现（core/arm64.c，均 clang 汇编/capstone 对拍编码）：①TBL/TBX：门 0xBFE08C00==0x0E000000，len=b14:13（表寄存器数=len+1）、op=b12（0=TBL/1=TBX）、Rn=表基址（寄存器号 mod 32 回绕）、Rm=索引向量；表 = 自 Vn 起连续 len+1 个寄存器 16B 级联，TBL 越界 lane 填 0、TBX 保留 Vd 原值，Q=0 只取/写低 8 字节；②SSHL/USHL：门 0x9F20FC00==0x0E204400（U=b29 区分有/无符号），移位量取 Vm lane 的 int8 有符号值：m≥0 左移（m≥8 全 0）、m<0 右移（SSHL 算术/USHL 逻辑，−m≥8 按符号填充），左移按无符号字节消除有符号左移 UB；③CMxx #0：门 0x9F208C00==0x0E208800，op6=bits15:10（100000 CMGT/CMGE、100110 U=1 CMLE、101010 U=0 CMLT；U=0+100110 为 CMEQ#0 放行至 r45 门），size B/H/S 有符号逐 lane 与 0 比较。**CMxx 块必须位于 MAXP 门之前（0xA800 形式 bits11:10=00 会撞 MAXP op10=00 非法分支）**。
  ② 单测（tests/test_core.c 新增 test_simd_tbl / test_simd_ushl_sshl / test_simd_cmzero，共 12 组断言：TBL 越界填 0/保留、Rn=31 表寄存器回绕；SSHL 左移截断/移位量 0/±8/−1/−127/−128 边界；CMxx 四向比较与 .4h size=01、Q=0 高半保持）；make check 全绿（build/check-r50.log，308 ok / failures=0）。
  ③ 探针推进链（diag_r49 复用 + diag_r48 step_hook + 新 diag_r50 环形缓冲）：TBL 闭环后停点 0x4010a8（sshl v0.16b,v0.16b,v2.16b=0x4E224400）→ SSHL/USHL 闭环后停点 0x4010ac（cmlt v0.16b,v0.16b,#0=0x4E20A800）→ CMxx 闭环后 init 不再停于未实现指令，转入 el0_da 按需分页循环：elr=0x401098（`ldur q0,[x6,#16]`，busybox 哈希/读循环）far 逐页 +0x1000 爬升（0x1a317000→0x1a400000，376+ 事件全 fsc=5 wnr=0 正常代管），最后事件 EVT375 far=0x1a400000（4MB 边界）后内核不再返回 EL0 → panic "Attempted to kill init! exitcode=0xb"。
  ④ 教训重申：①测试手写 movz/movk 常量把 b6 装成 0x80 引发一轮"LDUR 腐蚀"假象（实际是立即数抄写错位）——**64 位立即数必须脚本生成 movz/movk 半字序列**；②多组 SIMD 结果断言必须各自独立存储位（stur 不同偏移）再统一 ldr，否则寄存器互相覆盖（本轮吃过一次 3 FAIL）；③diag_r48 探针 MAX_EVT=160 线性缓冲抓不到致命中止（前面全被正常代管事件占满）——diag_r50.c 改环形缓冲保留最后 160 条即抓到 EVT375 终态。
  ⑤ 下一接棒建议：①探针盯 far=0x1a400000 的内核 do_page_fault 拒绝原因——**已符号化定位（tools/kernel-db 带符号 System.map，diag_r50f 捕获 800 条内核 PC）**：do_page_fault → lock_mm_and_find_vma → find_vma（mtree_range_walk）→ 无 VMA 覆盖 0x1a400000 → set_thread_esr → arm64_force_sig_fault（bad area → SIGSEGV），内核从未尝试分配页面；终态页表 walk：0x1a3ff000 rc=0 可解析、0x1a400000 rc=-1——用户页表确实终止于该 4MB 边界；②**0x401098 循环语义已反汇编定性**：busybox 字符集扫描（strspn 类：0x401060-78 对 NUL 结尾字符集建 32B 位图，0x401098-0x4010bc 每 16 字节批量测"输入字节 ∈ 字符集"，退出条件 = shrn v0.8b,v0.8h,#4 → fmov x2,d0 → bic x5,x2,x5 → cbz 后 x5≠0 即块内有命中）——**VA/PA 伪影修正（diag_r50x 双点 walk）：read 实际成功**——read 目标 VA 0x1a2ca150→PA 0x41ca2150 内容 = "#!/bin/sh\n# L4.2 真实用户态 init…" 完整脚本（MEMSEARCH 亦证实 PA 0x41ca2150/0x420df000 有完整文本）；真正的异常是**扫描起点 VA 0x1a2c9988→PA 0x41ca4988 内容 = "exec"+NUL 后接全零**：ash 内部 CTL 编码缓冲区只有 "exec" 4 字符，其后应有 0x86 CTL 标记的命令文本全缺，字符集（含 0x86）永不命中 → 无限扫描直至堆尾 SIGSEGV。真实调用方不会对空串调用该函数 → **上游应写入该缓冲区的数据从未落盘（疑 read()/字符串构建路径静默失败）**；③调用方已捕获（diag_r50f 首入现场）：x30=0x5160a0、x0=0x1a2c9988（首入即空）、字符集 x1=0x5b8c49（ELF 该处首字节 0x00 为字符串合法终点，x1 是位图循环推进后的终点位，非错位）；**"vbar_el1 腐蚀"假设已证伪**（diag_r50n 全程监视零变更，vbar 稳定为内核值；此前 SVC 打印中的 busybox pc 为陈旧 esr 噪声——SVC 捕获必须门在向量入口并用新鲜 esr ec=0x15，diag_r50f 已把捕获移入 snap_event 待复跑验证）；③b：修正后 SVC 取证（diag-r50o.log）解码：x8 为十六进制——0x60=96 set_tid_address、0x63=99 set_robust_list，**前 24 条全部是 libc 早期初始化调用，init 脚本的 read() 尚未发生**（ash 已开始解析空缓冲区）；③d：mem_write 监视（diag-r50u2/u3.log，链式 hook）定性：CTL 缓冲区 [0x1a2c9988,0x1a2ca150) 全程仅 memset 清零（pc=0x402be0-0x402c14）与两条元数据写（pc=0x4244a0/a4：381、136101），**无任何脚本文本写入**——ash 解析/编码环节在把脚本编码进 CTL 缓冲区之前就中断，read 数据（0x1a2ca150）与 CTL 缓冲之间的转换是缺口本体；③e：反汇编定位（0x515fb0 函数，ash readtoken 变体，w19 标志驱动）：扫描输入 x21=0x1a2c9988 应为完整 CTL 编码命令行 "exec 1>&0 2>&0"+标记（首 token "exec" 已在），**实际在 4 字符后截断**——下一轮：追查向 0x1a2c9988 写入 "exec" 的写入者及其后的截断点（可疑：行复制循环从 read 缓冲 0x1a2ca150 拷入时中断），对比真实硬件该缓冲应有 "exec 1>&0 2>&0\0" + 后续行；③f：PA 级全窗口写监视（diag-r50u7.log）定格 CTL 缓冲区完整写入史：内核 memset 0xcc 填充（0xc8e788，57 条）→ 内核清零（0xc8b958）→ ash 用户态 memset 清零（0x402bf0/0x402c00/0x402c14 多轮）→ 之后仅 "exec" 4 字节，**再无任何写入**——确证 ash 读入脚本后解析管线中断于首 token，缺口在 ash 行缓冲填充逻辑（或其依赖的某条未实现/误实现指令），沿 0x515fb0 解析函数与 0x4244a0 写入点继续；③g：RD 监视（diag-r50u8.log）证实脚本页被顺序 8 字节读取（内核拷贝循环，read 数据通路正常）；"exec" 写入者仍未捕获（发生在写监视窗口外或经内核直接映射路径）——下一轮可用 PA [0x41ca4988,0x41ca4b50) 全量无跳过监视 + EL0 指令级单步定位，或直接反汇编 ash readtoken（0x515fb0）中 x21 缓冲区的填充调用（0x515e18 前驱 0x515984/0x50dce0 链）；③j：**[修正] 此前「解析器读到偏移 29 停止」为计数伪影（r_cnt 自增被包在打印窗口内）——修正计数后（diag-r50w3.log）RD 0-199 显示 pgetc 连续正常消费脚本至偏移 122+，触发轨迹亦见 pgetc 循环（0x51481c→0x514820→0x514970/74/c0/c4→0x514830-38→回环）运转正常**；UTF-8 中 0x81 与 CTL 同值的嫌疑暂降级；③k：**读者函数已识别 = ash pgetc 路径**（0x5147f4 bl 0x579b24=read 包装 → 0x51481c ldrb w0,[x1],#1 → cbnz w0→0x514970 返回字符；=0 走 memchr 跳 NUL 路径）——字节 0xE6 返回后（经 0x514970）解析器停止读取脚本：下一轮在 0x514970 返回 0xE6 后做 EL0 单步/分支追踪，锁定解析状态机分岔点（重点怀疑带符号字节比较/负索引查表类指令）；③l：**编码器输出序列已重建（diag-r50x2.log，pc=0x518834 全量监视）**：对首行 "exec 1>&0 2>&0" 逐 token 写入 —— "exec"@0（4 字节）、"1"@0x28、"0"@0x50、"2"@0x58、"0"@0x80（0x28 步进 arg 表布局），**全程无 CTL 标记字节写入**；且 strcspn（0x401040）的 NUL 语义确认：NUL 是否终止取决于 bitmap[0] bit0（set 串不含 NUL 则 bitmap 位为 0 → 不终止）——即该 strcspn 依赖缓冲区中确有 CTL 标记才停止；下轮：对照 busybox 1.38 ash 源码 readtoken/expandarg 的 CTL 插入协议，确认缓冲区应有的 CTL 内容（如 0x86=CTLREDIR），再定位编码器为何未写标记（疑点：0x518828 的 0x81 分支其 flag [x20,#8] 来源）；③h：全量写监视（diag-r50v2.log）已捕获写入者：**pc=0x518834 逐字节写入 'e''x''e''c'（WR174-177）及偏移 0x28 处 '1'（WR186）**，另有解析结构写 pc=0x519eac/eb8（WR183/184）与计数写 pc=0x518d20/d34/518f74（WR196-198）——**缓冲区为增量构建、token 散布各偏移且间隙为零**，扫描从 x28=0 出发穿过零间隙找不到字符集成员（含 0x86）即直奔堆尾；疑点转为：①字符集 0x5b8c40..48 的 9 字节内容待从 ELF 读出确认语义；②缓冲区布局（token 间隙为零）是否符合 ash 设计，或解析器本应在 token 间隙写入 CTL 标记而未写；③i：**字符集语义已确认——ELF 0x5b8c40..48 = 87 83 81 82 84 88 89 85 86，即 ash CTL 标记段（0x81-0x89）**，扫描函数 = 「找下一个 CTL 标记」；缓冲区纯文本无 CTL → 永不命中。CTL 标记由 ash 的 addupto/parse 管线在 token 化时插入——下一轮追查：为什么解析缓冲区只有纯文本无标记（疑 CTL 插入代码路径未执行或其依赖指令缺口）；③c：无条件捕获前 40 条真 SVC（diag-r50s/t.log）完整链条定性：brk(0)→brk(0x1a400000)（SVC#11，堆扩展至 4MB 边界）→ rseq/getrandom/uname/getcwd → openat(AT_FDCWD) → fcntl(3,F_DUPFD_CLOEXEC,10) → close(3) → rt_sigaction(SIGINT/QUIT/TERM) → **read(fd=10, buf=0x1a2ca150, 0x3ff)（SVC#28）**——**终态 dump 实锤 read 目标缓冲区 0x1a2ca150 起仍整段全零——且 read 返回 344（长度正确）：数据在内核页缓存侧已是零 → 焦点收敛为 ramfs 页缓存数据页缺失（initramfs cpio 解包后 /init 的数据页未填充或被零页顶替），LDTR/STTR 整数路径 r26 已实现排除嫌疑**；③m：**strcspn NUL 语义终判（diag-r50w6/w7 位图取证 + w4 全量写监视）**：位图 q0=1（stp x6=1 强制 NUL 位）在栈上与 v4/v5 装载均正确、ld1 后变址写回正常（sp +0x20）——strcspn 在零缓冲上每次调用立即在首个 NUL 处返回 0，无限推进实为 ash 解析器以 NUL 为单位逐格步进（每格一次 strcspn 调用）直至堆尾；模拟器 SIMD 链（ld1/tbl/sshl/cmlt/shrn/bic/cbz）经位图取证全部正确——模拟器无缺口，缺口在 ash 解析器处理全零输入的协议层（真实 ash 的行缓冲此时应含 CTL 标记而非全零）；微驱动 t_r50d/t_r50e 入库；③n：**编码器输出序列终态解读（diag-r50x2.log ENC 0-7）**：首行 "exec 1>&0 2>&0" 的非分隔符字符被逐一写入 —— "exec"@0（连续 4 字节）、"1"@0x28、"0"@0x50、"2"@0x58、"0"@0x80（0x28 步进槽位，恰为非空格/非 & 字符），空格与 & 均未写入 —— 即 ash 的 token/arg 表构建已把各 token 首字符落到 0x28 步进槽位，但槽内其余字符与其后 CTL 标记全缺（ENC 监视 pc=0x518834 仅 8 次写即止，watch 上限 80 未触顶）；**下轮主攻：以 0x518834 为锚，向上追其所在编码函数的输入循环为何每 token 只写 1 字符即跳出（读侧 0x51481c pgetc 正常连续消费脚本，读/写严重失步）**；④（r50 SHRN 根因修复，dbba4c7）：**SHRN rn==rd 就地清零缺口**——shrn 实现先 memset 目标寄存器再逐 lane 读源，busybox strcspn 位图打包（shrn v0.8b,v0.8h,#4=0x0F0C8400，源目标同 v0）产出全零 → x2=0 → 扫描不停 → ash 解析器逐 NUL 步进 4MB SIGSEGV 即 kill-init 根因；定位工具=微驱动 t_r50d（busybox 真实 strcspn 0x401040-0x4010d8 拷入 0x1000，"exec"+CTL 集可复现，逐指令 hook dump 出 tbl=01/sshl=80/cmlt=ff/shrn=00 的断点）；修复=临时缓冲先算后回写（保留上半清零语义），双向单测（就地 cmlt 位模式→00 00 FF FF FF FF FF FF）+ make check 全绿；**修复后真机启动（diag-r50-final.log）：3e9 预算 err=0 无 panic 跑满，init 解析器已越过 CTL 扫描处理首行 echo（MEMSEARCH 0x41ca4a50 命中 L4-REAL-USERLAND 字符串、USERPA ascii=echo）——kill-init 阻塞链终结，验收仅差更大预算跑出串口 echo**；下轮：加大预算（如 3e10）重跑验收，串口出现 L4-REAL-USERLAND 即 tag milestone-l4-userland；④每闭环一组即探针复跑（CLI boot rc 不可信，以探针 rc/err 为准）；⑤（SHRN 修复后首次大预算验收，diag-r50-big.log）：3e10 预算跑到 **14.8 秒内核时钟**后 init 再次 SIGSEGV（el0_da → get_signal → do_group_exit → panic exitcode=0x0000000b）——已远超原 CTL 扫描卡点（此前秒级即死）；内核寄存器转储未出现在串口日志（pc/far 行缺失，暂无故障 VA）；下轮主攻：给探针补 EL0 数据中止 far/esr 捕获（挂在既有 take_sync_abort 快照链之前、勿改既有路径）或开内核 far 打印，定位 14.8s 处的缺页 VA 再沿 SIMD/访存长尾修下一个缺口（已补探针 EL0-DA 捕获 @vbar+0x400 ec=0x24，diag-r50-da2.log 前 8 条：far=ffffc172eff0 内核栈区 COW、0x5f8120/0x5ef9f8/0x5f17e8/0x5f3040 用户区按需分页、0x5f04f8 esr=9000004F 已知 COW 重试环——均为内核可处理形态，**致命中止在 8 条上限之后，下轮加大上限或记最后一条**）；⑤达成后按 tools/init-l4.sh 验收串口 `L4-REAL-USERLAND` 并打 tag `milestone-l4-userland`。
  证据：build/check-r50.log（make check 全绿 308 ok）、build/diag-r50b/c.log（TBL→SSHL→CMxx 停点推进）、build/diag-r50d.log/.err（step_hook 取证：376 事件按需分页循环）、build/diag-r50e.log（环形缓冲：终态 EVT375 far=0x1a400000）、tools/diag_r50.c（环形缓冲探针入库）、tools/t_r50b.c/t_r50c.c（微型直驱）、commits 本轮（f211e14 TBL/TBX、844efdb SSHL/USHL、7e00bf8 CMxx#0）。
- 2026-12-04 · **r48「EL0 取指 FETCH_FAULT」定性纠偏 + busybox SIMD 长尾再闭环 4 组（MAXP/MINP、LD1/ST1 多结构后变址、USHR/SSHR、BIC）——0x400d4c 实为未实现指令 UMAXP（err=1=ARMEMU_ERR_ILLEGAL_INSN，r48 把 err 枚举误读成 FETCH_FAULT；diag_r49 探针 dump 四级描述符全绿：L3=PAGE、PA=0x4200bd4c 在界内）**。init 依次越过 0x400d4c(UMAXP)→0x40107c(LD1 post)→0x40109c(USHR)→0x4010a0(BIC) 停点推进至 **pc=0x4010a4 新停点（TBL v0.16b,{v4.16b,v5.16b},v1.16b=0x4E012080 未实现）**，`L4-REAL-USERLAND` 未达成。
  ① 定性纠偏：diag_r49 探针（tools/diag_r49.c，emu64_run 停机后 armemu_dbg_walk_dump 逐级 dump）实证 0x400d4c 的 walk rc=0、L3=0x002000004200bfc3（PAGE）、PA=0x4200bd4c 在 memsz 内，PC 处指令字 = 0x6E23A464 = UMAXP v4.16b,v3.16b,v3.16b——r48 停点真实身份 = 未实现指令（err 枚举：1=ILLEGAL_INSN、2=FETCH_FAULT，勿再混淆）。
  ② 四组实现（core/arm64.c，均 clang 汇编/capstone 对拍编码）：①MAXP/MINP：门 0x1F20F000==0x0E20A000，pairwise 语义 d[2i]=op(n[2i],n[2i+1])、d[2i+1]=op(m[2i],m[2i+1])（与 ADDP 同构），bits11:10=01 MAXP/11 MINP（00/10 非法），有符号比较必须 int64_t（曾因 uint64 宏比较丢符号翻车一轮）；②LD1/ST1 多结构后变址：门 0xBF800C00==0x0C800C00，bit23=1+bits11:10=11，Rm=31 立即写回（reg数×(q?16:8)）/否则寄存器写回（访存成功后写回，同 r41 纪律）；③USHR/SSHR：门 0x1F00FC00==0x0F000400，shift = 2*esz − immh:immb（8 位 bits[23:16]），Q=0 高半保持；④BIC：门 0x9FE0FC00==0x0E601C00（3-same size=01 区分 AND/BIC/EOR/ORR，bit21=1），Vd = Vn & ~Vm。
  ③ 单测（tests/test_core.c 新增 test_simd_maxp_minp / test_simd_ldst_post / test_simd_ushr / test_simd_bic，双向含非法形式拒绝）；make check 全绿（build/check-r49m.log，failures=0）；三件套+探针重编。
  ④ 教训重申：测试手写编码的 Rn/Rd/imm 位段连环踩坑 6 处（0x3CC00041 实为 [x2]、0x3C800042 实为 [x2]、0x4CDFA024 bits11:10=00 非后变址等）——**STUR/LDUR 的 imm9 与 Rn 共用低 12 位，一切编码必须 clang/capstone 对拍**；另 build/armemu 不在 make all 里，改 core 后必须显式 `make cli`（本轮曾用旧 armemu 跑空一轮 boot）。
  ⑤ 下一接棒建议：①探针复跑（tools/diag_r49.c 30 亿预算）盯 pc=0x4010a4 新停点 TBL v0.16b,{v4.16b,v5.16b},v1.16b=0x4E012080（表寄存器对查找，2-reg 表 + index vector）——实现后继续沿 SIMD 长尾推进；②每次修复后直接探针定位新停点再实现（CLI boot rc 不可信）；③达成后按 tools/init-l4.sh 验收串口 `L4-REAL-USERLAND` 并打 tag `milestone-l4-userland`。
  证据：build/check-r49m.log（make check 全绿）、build/boot-r49e.log/.err（boot 回归至 Run /init）、build/diag-r49b/f/g.log（三轮探针停点定位：UMAXP→LD1 post→USHR→BIC→TBL）、tools/diag_r49.c、commits 本轮。
- 2026-12-04 · **step_hook 入口快照取证闭环 + init SIGSEGV 根因修复（SIMD regoff 缩放 S 位）——r45 停点 `str s0,[x0,x3,lsl #2]`（0x402b98）的 far=x0+(x3<<32)=0x11a2ca610 实锤为缩放移位错（旧码 `amt=8ull<<size`=32），修复后 init 越过该停点（67 个入口事件、无 panic），新停点 = EL0 取指 pc=0x400d4c 以 FETCH_FAULT(err=1) 停机（mmu_walk 成功但 pa+4>memsz，未走中止注入），`L4-REAL-USERLAND` 未达成**。
  ① 取证基建两件：①新增探针 tools/diag_r48.c——step_hook 在 pc==VBAR_EL1+0x400（来自低 EL 的同步异常向量入口）时快照 elr_el[1]/far/esr/spsr + 用户态 x0..x8/sp + elr 处指令字（armemu_dbg_walk_dump 翻译取指，全在内核 mrs 之前），限容 MAX_EVT=160；②emu64_run 修复（core/arm64.c，纯增量）：中止注入路径 `continue` 前补调 step_hook——旧代码该路径跳过 hook，探针在向量入口永远看不到中止事件（r48b 首跑 18 个事件全为 SVC、零中止即此根因）。take_sync_abort 未动一字节。
  ② 根因闭环：r48b 补调 hook 后 55 事件全录，致命 EVT54 = ec=0x24 fsc=5 wnr=1 elr=402b98 far=0x11a2ca610 x0=0x1a2ca610 x3=1 insn=0xBC237800（capstone 解码 = `str s0,[x0,x3,lsl #2]`）。far = x0+2^32 与旧码 `amt = sh ? (8ull<<size) : 0`（size=2 → 32）精确吻合。修复 = `amt = sh ? size : 0`（S 位 == log2(访问宽度) == size，与整数块 shamt=size 一致）。
  ③ 双向单测（tests/test_core.c test_simd_ldst_regoff 追加）：`str s0,[x1,x3,lsl #2]`（0xBC237820，x3=1 落 [x1+4] = 0x5A5A5A5A 正向）+ ldr s 读回往返 + 基址/偏移寄存器不破坏反向；make check 全绿（build/check-r48.log，failures=0，无 FAIL）。
  ④ 回归：CLI boot（build/boot-r48.log/.err，30 亿预算）无 panic、串口至 `Run /init as init process` 后静默（CLI rc 不可信，重申以探针为准）；修复后探针复跑（build/diag-r48d.log，与 r48b 同预算）rc=-1 err=1 于 pc=0x400d4c（EL0 取指故障，预算未耗尽），事件 55→67，init 推进越过 0x402b98 停点继续运行（进入 fork/exec 区域，elr 覆盖 0x405394/0x417740/0x420148 等）。
  ⑤ 下一接棒建议：①探针盯 pc=0x400d4c 取指故障——mmu_walk 成功但 pa+4>memsz（0x44000000），疑用户 L3 描述符给出越界 PA 或块描述符被当页描述符解析，dump 四级描述符即可定位；②若为 busybox 新代码页需求填充，查内核 demand paging 的取指侧按需分页是否走通（EVT65 ec=0x20 取指中止曾正常代管，独此例失败）；③达成后按 tools/init-l4.sh 验收并打 tag `milestone-l4-userland`；④教训：改共享 run 循环后必须验证探针二进制确为最新（本轮 diag_r48 曾用旧二进制复跑误导一轮）。
  证据：build/check-r48.log（make check 全绿）、build/boot-r48.log/.err（无 panic boot 回归）、build/diag-r48b.log/.err（修复前取证：EVT54 + hook 漏调定性）、build/diag-r48d.log/.err（修复后复跑：越过停点 + 新停点现场）、tools/diag_r48.c。
- 2026-12-04 · **r46 插桩清理 + 干净构建复跑验证：确认 r46「每轮从 _start 重启、argc 垃圾」全为探针伪影（根因 = r46 取证时误删 take_sync_abort 的 `e->elr_el[1] = e->pc;`，该行已恢复至 HEAD）；干净构建复跑完整复现 r45 基线行为（ERET-EL0 ×49 推进后 init 用户态 el0_da SIGSEGV 0xb panic），无新停点暴露，`L4-REAL-USERLAND` 未达成**。
  ① 清理：`core/arm64.c` 的 r46 取证插桩（mem_write 五组栈区/fatalval/argc 槽/put_user/pt_regs 监视 + el1-user-fallback + take_sync_abort el0-da 补记 + elr 读写监视 + step mrs/msr elr 监视）全部移除，文件与 HEAD（r45 版）逐字节一致（elr 修复行本就在 HEAD 第 583 行，diff 中不含）。tools/diag_r46.c 探针入库留证（其依赖的 core 侧 [el0-da] 打印已随插桩移除，复用需按 HANDOFF r47 ①重新注入或改走 emu64_set_step_hook）。
  ② 复跑验证（build/boot-r47.log/.err，干净构建，显式 --dtb build/board.dtb --initrd build/rootfs.cpio.gz，30 亿预算）：`Run /init as init process` → init EL0 推进（ERET-EL0 ×49，elr 终点 0x4244a4，新推进点）→ el0_da SIGSEGV panic（exitcode=0xb），与 r45 基线一致；make check 全绿（build/check-r47.log，failures=0）。**教训重申：改共享异常路径（take_sync_abort 等）前必须核对不破坏 elr/far/esr 写入次序——r46 的一整轮取证被单行误删污染**。
  ③ 下一接棒建议：沿用 r45 ⑦——①探针取证 el0_da 现场时**勿改 take_sync_abort**，改用 step_hook 在 pc==异常向量入口时快照 elr_el[1]/far/esr（内核入口早期 mrs 之前）；②排查方向仍为按需分页对 SIMD 大块 store 的中止重试路径或栈边界；③达成后按 tools/init-l4.sh 验收并打 tag `milestone-l4-userland`；④CLI boot rc=0≠halted，以探针 rc/err 为准。
  证据：build/check-r47.log（make check 全绿）、build/boot-r47.log/.err（干净构建复跑：r45 基线复现 + ERET-EL0 ×49 + panic 现场）、tools/diag_r46.c（r46 探针入库留证）。
- 2026-12-04 · **busybox SIMD 指令长尾批量闭环（12 条，commits `24539bd`/`ddb24f2`/`28174f1`/`ea3cb7d`/`772a851`）+ MOVI/LDP-STP 两个门漏判根因修复 + semihost 误判假设证伪**——init 越过全部已知 SIMD 停点在 EL0 持续推进（ERET-EL0 ×49，PC 覆盖 0x400640→0x56fa5c→0x4c2de4 动态初始化区），最终 init 用户态数据中止（el0_da）SIGSEGV 0xb panic，`L4-REAL-USERLAND` 未达成。
  ① FMOV 标量两向 + CNT（`24539bd`）：D→X/GPR→Vn 双向（门 0xFF3FFC00，clang 对拍），CNT 字节 popcount（门 0xBF3FFC00==0x0E205800，q=0 上半保持）；EL1 SVC semihost 白名单（imm16==0 且 x0∈{0x03,0x04,0x18}）落地——但 r44 的"CLI rc=0 疑 semihost 误判"被证伪：diag_r45 探针证明 halted=0，CLI rc=0 为 CLI 层行为（探针 rc/err 才是权威，重申）。
  ② ADDV + LD1/ST1 多结构 + CMEQ#0/reg + SHRN（`ddb24f2`/`28174f1`）：ADDV 门 0xBF3FB800==0x0E31B800；LD1/ST1 门 0xBFBF0C00==0x0C000000（reg 数=b15:12 nibble 7/6/2/A→1/3/4/2，8 字节分块读写）；CMEQ#0 门 0xBF3FFC00==0x0E209800；CMEQ-reg 门 0xBFFCFC00==0x2E208C00；SHRN 门 0xBF00FC00==0x0F008400（shift=16esz−immh6）。
  ③ **两个门漏判根因（每条都吃掉一轮迭代，教训务必记住）**：①MOVI 门（顶字节 0x0F/0x4F/0x6F 且 bit10=1）把 SHRN/BIT/EXT 等 0q101111 移位/提取类误截胡执行成 MOVI——修复补 bits21:19==0（MOVI imm8[7:5] 在 b18:16 自由，b21:19 恒 000）；②LDP/STP SIMD 门 (b26&&b27:29==5) 缺 b25 检查，把 3-same（b25=1）误拦进 mode=0 非法分支——修复补 b25==0。**任何新增 0x0F/0x4F/0x6F 顶字节的 SIMD 块都要复核这两个门的交叉覆盖**。
  ④ BIT + EXT + CMHS（`ea3cb7d`/`772a851`）：BIT 门 0xBF00FF00==0x2E001C00（Vd=(Vn&Vm)|(Vd&~Vm)，注意实测编码 b21=1 与 3-different 布局直觉相反）；EXT 门 0xBFE0FC00==0x2E004000（拼接 Vn:Vm 从 imm4 取段，busybox 高低半交换）；CMHS 门 0xBFFCFC00==0x2E203C00（U=1 opcode 001111，无符号 lane>=），同步把 CMEQ-reg 门 Rm(b20:16) 放开（旧门锁死 Rm=0）。
  ⑤ 单测（tests/test_core.c test_simd_fmov_cnt p1–p10）：fmov 双向、cnt 8b/16b、addv、st1/ld1 往返、cmeq#0/reg 正反向、shrn、bit、ext、cmhs 正反向；探针（tools/diag_r45.c）逐条取证修正手写编码位段错误 **7 处**（stur q Rn、dup Rn/Rd、fmov Rd、LD1 reg 数 nibble、BIT b21、ext Rd=31、CMHS 测试自身 v3 未初始化——全部遵循"位段以 clang/capstone 实测为准"）。
  ⑥ boot 回归（build/boot-r45c/d/e/f.log/.err，各 30 亿预算）：r44 停点 0x4256b8 消失，EL0 推进跨越哈希/strlen/memcpy 等全部 SIMD 子程序（ERET-EL0 ×25→49），最终 `Run /init as init process` 后 **init 用户态数据中止（内核 el0_da → get_signal → do_group_exit，exitcode=0xb）** panic；diag_r45 复跑 30 亿预算全耗尽于 EL1 panic 循环（ffff800008c8c170），**EL0 da 的 far/elr 未被捕获**。⑥（r50 验收达成，diag-r50-final3.log）：**串口实证 `L4-REAL-USERLAND: busybox init started on arm-emu (pid 1)`**——SHRN 就地清零（dbba4c7）+ SIMD regoff 负偏移 32 位截断（7520f1c）双修复后，init 以真实 Debian arm64 busybox 用户态在串口打出验收行；探针 budget 耗尽停于 pc=0x400404 err=1（下一停点，init 后续 echo/命令链的 SIMD 长尾继续）；定位链：EL0-DA far/esr/elr 捕获（vbar+0x400）→ far=0x11a2c9a81 bit32 污染 → 微驱动/反汇编定位 ldr q0,[x3,x5] → off uint32 截断根因；

⑦（r50 验收后新停点）：探针 budget 耗尽停于 pc=0x400404 err=1——`brk #0x3e8`（glibc 早启动 abort 陷阱，0x400c00 memcpy 函数同区）；前文 0x4003f4 mov x8,#0x87（rt_sigprocmask）+ mov x0,#1 + svc #0——到达 brk 说明前置系统调用链有失败返回（模拟器/内核侧）；下轮：先探针抓该 svc 的 x0 返回值与调用上下文，再定位是内核信号栈帧（sigframe）缺口还是模拟器系统调用返回值缺口；  ⑦ **下一接棒建议**：①给 diag 探针加 el0_da 取证（记录 ESR_EL1/far_el/elr_el1 中止现场，替代 EL0 PC 环形缓冲）定位 init SIGSEGV 的用户态指令与访存地址；②排查方向：用户页表按需分页对新增 SIMD store（stur q / st1 大块）的中止重试路径、或栈区访问边界；③达成 L4-REAL-USERLAND 后按 tools/init-l4.sh 验收并打 tag `milestone-l4-userland`；④CLI boot rc=0≠halted 的教训重申——以探针 rc/err 为准。

⑧（r50 BRKRET 捕获，diag-r50-brk.log）：brk 处 x0=0（rt_sigprocmask 成功返回）仍达 brk #0x3e8——即 glibc abort() 的 __builtin_trap 兜底被走到：前置 raise(SIGABRT/SIGKILL) 未能终止 init → **EL0 信号投递路径（内核 setup_sigframe/sigreturn，或模拟器信号栈帧访存）是下一个缺口**；且需回溯 abort 的上游触发者（busybox 早启动为何调 abort，14.8s 处原 el0_da 与信号投递是否同源）；下轮：探针抓内核 force_sigsegv/get_signal 路径或直接审内核 signal.c 的 sigframe 写入，配合 14.8s el0_da 现场（far/elr 已捕获）交叉定位；  证据：build/check-r45.log（make check 全绿）、build/boot-r45c/d/e/f.log/.err（四轮 boot 推进 + panic 现场）、build/diag-r45.log/.err（停点取证）、tools/diag_r45.c、tests/test_core.c（p1–p10）、commits `24539bd`/`ddb24f2`/`28174f1`/`ea3cb7d`/`772a851`。

⑨（r50 SVC 跟踪，diag-r50-svc.log）：brk 前系统调用链已列出（set_robust_list/pipe2/getrandom/clock_gettime/prctl/getpid/rt_sigaction×5/uname/getcwd/openat/fcntl/close/read 等，形态正常），**返回值尚未捕获**（捕获条件须改在 ERET 回用户处记 x0）；下轮：补 ERET 返回值捕获找出非 0（负 errno）返回者，即可定位 abort 上游——优先怀疑 rt_sigaction×5 与 14.8s 信号投递缺口同源（内核 sigframe 路径）；- 2026-12-04 · **SIMD 寄存器偏移访存根因闭环（commits `5fce5cf`/`f7bba15`）+ r43 遗留 LDUR/STUR 收尾提交；init 越过 rseq 停点推进到动态初始化，新停点 = busybox `fmov d31,x0`（0x4256b8，非法指令）**。串口 `L4-REAL-USERLAND` 未达成。

⑩（r50 ERET 返回值捕获，diag-r50-svc2.log）：brk 前系统调用链返回值已捕获——**SVC #6 getrandom(0x5f7f18,8,flags=1=GRND_NONBLOCK) 返回 -EAGAIN（-11）**，链上唯一负返回，from=0x42564c（glibc 栈保护 canary 初始化）；其余系统调用返回均正常；假设：模拟器无熵源 → 内核 crng 不初始化 → getrandom 持续 -EAGAIN → glibc 回退（/dev/urandom）也依赖 crng → fail → abort() → brk（与 14.8s 信号投递为同一 abort 链）；下轮：a）探针/串口确认 glibc "Fatal glibc error: entropy" 类输出；b）修熵源——候选：模拟器实现 rn_dr 随机寄存器、内核 cmdline 加 random.trust_cpu=on + emulate 防护位、或让 cntvct/cntpct 抖动供 jitter entropy；c）修通后 init 后续验收行（uname/子进程/ps）应齐备；  ① r43 收尾（`5fce5cf`）：SIMD LDUR/STUR（Q 形式 opc 判定按 clang 基准：size=00 且 opc≥2 为 16 字节）+ 双向单测 test_simd_ldur_stur + diag_r43 探针入库；make check 全绿。

⑩b（r50 熵源修复实测，diag-r50-seed.log）：已落地 FEAT_RNG 暴露（id_pfr0 bits24-27=1）+ RNDR/RNDRRS xorshift 实现 + bootargs random.trust_cpu=on + DTB /chosen rng-seed（mkdtb.py），make check 全绿；**实测 getrandom 仍 -EAGAIN**——内核 6.1 的 rng-seed 信任需 CONFIG_RANDOM_TRUST_BOOTLOADER/trust_bootloader 参数，且 crng 初始化确认机制未审（串口无 "crng init done"）；下轮：a）bootargs 加 random.trust_bootloader=on 重试；b）审内核启动日志 random 子系统初始化顺序；c）确认 -EAGAIN 与 abort 因果（glibc 对 getrandom -EAGAIN 本应有回退，abort 触发者仍可能是别的）；  ② r43 停点根因闭环（探针 diag_r44 取证，tools/diag_r44.c）：停点 `str w0,[x3,#4]`（far=4）上游 = glibc `rseq_register_current_thread`：`bl memset`（0x4025c0）以 dst=x20+TLS 偏移（0x1a2c87e0，x20=tpidr_el0 全程正常）调用，**返回时 x0 被清零** → x3=0 → `str w0,[x3,#4]`（cpu_id=-1 标记）写 far=4 → fsc=5 内核 SIGSEGV kill-init。逐条盯 memset 内部四条 SIMD store 定位：**`str q0,[x0,x3]=0x3CA36800` 执行后 x0 由 0x1a2c87e0 变 0 且内存未写**。微型驱动直驱 step()（tools/t_r44.c）复现：指令被"成功"消费、x0 清零。

⑩c（r50 熵源修复三连实测阴性，diag-r50-seed2.log）：trust_bootloader=on 亦无效——getrandom 仍 -EAGAIN、brk 停点不变；**⑩ 假设降级**：getrandom -EAGAIN 在 glibc 本有回退（未必是 abort 触发者），brk 的直接触发者待重查（建议：探针抓 abort 调用链 lr 回溯 + 对比真机该 svc 序列）；已落地的 FEAT_RNG/RNDR/rng-seed/trust_cpu 基础设施保留（make check 全绿，对后续熵路径有益）；下轮：a）以 brk 为锚回溯调用链（lr/lr²）定位 abort 的 glibc 函数名（无符号表可对 Debian busybox-static 同版本重排）；b）或抓 0x400404 前最后 N 条 SVC 的完整参数；  ③ 根因：整数寄存器偏移访存块门 `(insn & 0x39200C00) == 0x38200800` **漏查 V 位（bit26）**，SIMD regoff 形式（0x3C 域）落入后被当 opc=2 整数符号扩展加载执行（rt=0 → rd_w(x0, sign_ext_byte=0)）。修复：①门改 `(insn & 0x3D200C00) == 0x38200800` 排除 V；②SIMD LDUR/STUR 块扩展 bit21=1 regoff 形式（opt=3 LSL/UXTX、2 UXTW、6 SXTW，S 缩放，无写回）。双向单测 test_simd_ldst_regoff（store 落内存 + x0 保持 + 非法 option 拒绝）；make check 全绿（254 ok / failures=0）。commit `f7bba15`。

⑩d（r50 abort 调用者定位，ABORT lr=0x41a2b8）：brk 停点上层的 abort 触发结构已解码——0x41a2a4 bl 0x4c7890 为原子交换（swpa，全局 0x5f38d8，BSS 标志），**旧值==NULL（首次）即 bl abort（0x400380）**，非空走 0x403680 正常路径——形态为「未初始化即使用」检查（疑 longjmp 未初始化 jmp_buf / 双重检查反转逻辑）；调用者函数从 0x400380 前另有函数（0x41a1c4 循环体、ldrb [x20,#1] cmp #0x73 字符解析——似 ash/字符处理）；下轮：a）抓该全局 0x5f38d8 的写入序列（wr_hook 监视）确认初始化者是否被跳过；b）反汇编 0x41a1c4-0x41a2b4 完整函数还原语义；  ④ boot 回归（build/boot-r44.log/.err，30 亿预算）：rseq far=4 停点消失（18 次 el0-abort 全部为 fsc=5 按需分页被内核正确代管），`Run /init as init process` 后 init 在 EL0 持续推进（ERET-EL0 ×25，PC 0x400640→0x468e94→0x427ca0→0x42564c 动态初始化区）。注意：CLI boot 以 rc=0（emu64 halted，疑某 EL1 SVC x0 恰为 0x18 误触 semihost SYS_EXIT 契约）提前停止，diag_r44b 探针复跑同预算则停在 rc=-1 err=1——两路证据共同指向新停点。

⑩e（r50 GFLAG 访问序列捕获，diag-r50-gflag.log）：全局 0x5f38d8 全程仅 2 次访问——①读旧值=0（w=0 val=0，即 aboe 检查点）②随后写 0xffffa8fb4000（w=1，**内核态指针**）——「预期初始化者」在检查点前从未写过该用户 BSS 标志（假设成立），且随后被内核地址写入（污染源或是内核侧误写用户页，疑似与 14.8s 前的信号/内核路径相关）；下轮：a）探针抓写 0xffffa8fb4000 时的 pc/el（wr_hook 内补 user_e->pc/el 打印）定位污染者；b）同时确认该全局的 glibc 语义（对 Debian busybox-static 同版本重排符号）；  ⑤ 新停点定性：busybox **pc=0x4256b8 `fmov d31,x0`**（V=1 SIMD↔通用寄存器标量搬运，未实现 → 非法指令；其后 `cnt v31.8b` 同样未实现）——busybox 初始化哈希/随机序列。**下一接棒建议**：①实现 FMOV 标量两向（GPR→Vn 低 64 位/上半清零；Vn→GPR）+ CNT，编码以 capstone 对拍（fx 教训：位段以实测字节为准），双向单测后 boot 回归；②查 CLI boot rc=0 的 semihost 误判路径（建议 EL1 SVC semihost 契约增加 imm16==0 且 x0∈{0x18,…} 白名单，避免内核 syscall 实参 0x18 误停机）；③达成后按 tools/init-l4.sh 验收序列冲 `L4-REAL-USERLAND`。

⑩f（r50 x22 来源解码，0x41a1c4-0x41a294 反汇编）：x22=bl 0x44ea60（mmap 包装，x0=0/x1=对齐尺寸）返回值=0xffffa8fb4000——**实为合法用户 mmap 区地址**（栈顶之下，非内核指针，⑩e 判断修正）；abort 路径=mmap 成功后原子交换（0x41a2a4）旧值==0 → bl abort（0x400380）——glibc 语义（疑 arena/锁初始化检查）需符号对齐确认；下轮：a）下载 Debian busybox-static 1.38.0-3+b2 dbgsym 重排符号命名该函数与 0x400380（abort）；b）或对比真机同脚本执行序列；c）确认后按缺口类别（模拟器指令/内核语义）修复；  证据：build/check-r44.log（make check 全绿 254 ok）、build/boot-r44.log/.err（rseq 停点消失 + Run /init 后 EL0 推进现场）、build/diag-r44.log/.err（memset 内部四条 store 逐步取证 + [x4]/tp 全量现场）、build/diag-r44b.log/.err（复跑停点 pc=0x4256b8 err=1）、tools/diag_r44.c、tools/t_r44.c（微型直驱复现器）、tests/test_core.c（test_simd_ldst_regoff/test_simd_ldur_stur）、commits `5fce5cf`/`f7bba15`。

⑩g（r50 串口实锤，diag-r50-abort.log）：串口出现 **"malloc(): corrupted top size"**——glibc 堆顶 chunk 的 size 字段被越写破坏，abort()/brk 即其兜底（0x400380=abort、0x41a100=__libc_message_impl 符号经 dbgsym 重排确认）；即 init 后续命令链中存在内存越写（模拟器某条访存/指令缺口或模拟的内核拷贝路径缺口）；下轮：a）探针监视堆顶 size 字段地址（brk 堆末尾）的写入序列，定位越写者 pc；b）回查该轮新增指令实现（regoff/SHRN 等）与堆元数据写入的交叉；- 2026-12-04 · **r41「COW PTE pfn 域污染」定性纠偏 + 权限中止 FSC 编码根因修复（commit 本轮）——FSC 此前误用 0x2F（非法编码），内核 fault_info[0x2F]=do_bad → SIGSEGV kill-init，do_page_fault/COW 从未执行；修复为 0x0F（L3 权限错误）。修复后 /init 首次真实跑起来（ERET-EL0 ×15、fsc=5 按需分页 + fsc=0x0F COW 均正常代管），新停点 = init 跳入全零页（pc=0x4025f0 处 insn=0x00000000，err=1）静默挂死，L4-REAL-USERLAND 未达成**。

⑩h（r50 堆顶监视阴性，diag-r50-heaptop.log）：监视 0x1a3fff00-0x1a400000（堆段末尾 256B）全程 0 写入——top chunk 的 size 字段不在堆段末尾（top chunk=已用空间末尾，位置随分配动态，且 malloc 块对齐后 size 字段可能在任意页）；下轮：a）经 brk 跟踪（SVC x8=0xd6 返回值）+ glibc malloc 内部逻辑推算 top chunk 实际地址再重挂监视；b）或抓 "corrupted top size" 判定读点（__libc_message 调用前最后一条对堆的 ldr）反推被破坏地址；c）同时排查该轮新增指令实现（regoff/SHRN）与堆元数据的写入交叉；  ① r41 定性纠偏（探针链 diag_r42/diag_r42b/diag_r42d 实证）：①`__set_pte_at.constprop.0`（0x8304250，写出点 0x8304298 `str x19,[x20]`）9 次写出实参 pfn 全干净（如 0xe80000432faf43，bits45/46=0）；②「污染」叶子 0x600000420dbfc3 实为 protection_map[__P001]=0x0060000000000fc3（bits 53,54=PXN|UXN，Image/vmlinux 双向核对一致）| 0x420db000——**合法 RO 文件映射 PTE，无任何污染**（r41 的 0x600000000000 是十六进制位宽误读）；③prot 值（x1）、movk x2/x4（0xFF9FFFFFFFFFFFE3 / 0x006000000000000C）、orr-imm 2^50、orr-sh-lsl12 双向单测全部正确执行。

⑩i（r50 堆尾监视全零，diag-r50-heaptop3.log）：正确堆尾窗口（0x3d6de000-0x3d6deb20）64 条捕获全为零值清零写（pc=0x402660-0x402694，brk 扩展清零路径），无越写者——"corrupted top size" 的破坏写可能发生在窗口开启前（早启动期）或破坏形态为读侧判定异常；下轮：a）把监视窗口前移至 brk 初启（0x3d6de000 前的旧堆区）并全程记录非零写；b）或对比真机 glibc 同脚本 malloc 序列确定 top chunk size 的期望值；c）或优先排查 init 后续命令链（uname 等）新增访存指令实现的正确性（双向单测补强）；  ② 真因闭环（diag_r42e 轨迹窗口）：2f 写中止的内核处理路径 = el0t_64_sync → el0_da → do_mem_abort → **do_bad** → arm64_notify_die → arm64_show_signal（SIGSEGV），do_wp_page/wp_page_copy 从未出现——do_mem_abort 按 `fault_info[esr&0x3F]` 派发，0x2F 落 unknown 区。ARM64 权限错误 FSC 合法编码 = 0x0D/0x0E/0x0F（L1/L2/L3），模拟器 take_sync_abort 调用点（mem_read/mem_write）误用 0x2F。修复 = 两处 0x2F→0x0F + 注释/单测同步（test_el0_perm 断言改 FSC=0x0F）。

⑩k（r50 MSTRAP 假阳性，diag-r50-mstrap.log）：唯一 MSTRAP 捕获为栈上 memset（x0=0xffffcdcf7e70 x2=0x1a0，lr=0x468e4c，全在栈区）——数值比较误中（栈 VA > brk），无 brk 越界 memset；下轮：a）改用符号级定位——dbgsym 重排后直接读 __libc_message_impl 调用点（0x41a2b0 bl 0x403680 的实参=消息串指针）还原 glibc 报的错误上下文；b）或抓 abort 前最后一次对堆顶 chunk 头的写（需先从 malloc 状态推 av->top）；c）嫌疑面收缩：既无越界 memset，破坏可能来自已修缺口的残余效应（早启动期写入）或未实现指令的静默错写；  ③ 修复后 boot 实测（build/boot-r42.log/.err、boot-r42b）：内核走完 init 启动链，`Run /init as init process` 后 ERET-EL0 ×15，用户 PC 多样化（0x468dd8/0x402660/0x467854…），far=0x5f3040/far=0x1a2c8020（brk，x8=0xd6=brk 系统调用）fsc=5 翻译错误与 far=0x5f04f8 fsc=0x0F 权限错误全部被内核正确代管；0x5f04f8 COW 后不再复现重试环。

⑩l（r50 LIBMSG 解码，diag-r50-libmsg3.log）：__libc_message_impl 入口实参还原——str0="glibc: fatal"（x0=0x594020）、str1="%s?"（x1=0x599d78）——glibc 通用致命错误处理器（具体子消息在后继 varargs，需继续抓 x2+ 与 vsnprintf 后的拼串）；abort 链闭环为：init 后续命令链 → 某处 glibc fatal → __libc_message_impl → abort → brk；下轮：a）抓 x2/x3 varargs 与 glibc 拼串缓冲区（vsnprintf 目标）还原完整错误文本；b）据此定位模拟器缺口类别；c）验收主目标已达成（tag milestone-l4-userland），此为纵深优化方向；  ④ 新停点定性（diag_r42f EL0 PC 采样）：ERET-EL0 15 后 init 无任何中止/系统调用陷入，200 亿指令预算内静默挂死；pc=0x4025f0 处指令字 = 0x00000000（全零页），err=1。疑点 = busybox ELF 装载器（疑似 brk/mmap 零页需求填充链路）跳入了未正确填充的代码页——下一轮从「谁把全零页映射进 0x402000 段/0x4025f0 跳入点上游」接棒。

⑩m（r50 LIBMSG varargs 实锤，diag-r50-libmsg6.log）：x2=0x594b70 指向完整消息串=**"malloc(): corrupted top size"**（与串口输出一致）——abort 链完整闭环：init 后续命令链 → malloc 堆破坏检测 → __libc_message_impl("glibc: fatal"/"%s?"/"malloc(): corrupted top size") → abort → brk；破坏源仍待定位（堆尾监视未见越写，破坏或在更早的已用堆区）；下轮：a）dbgsym 符号化 malloc 相关调用点（0x44ea60=mmap、0x4517ac 等）追踪堆 chunk 链；b）或对比真机同脚本 malloc 返回序列定位首个异常分配；c）验收主目标已达成，此为纵深优化方向；  ⑤ 接棒建议：①探针盯 0x4025f0 跳入点的上游（x30/ELR 链）与 ELF loading 的 mmap/brk 映射内容填充（demand paging zero page vs文件页读入）；②核对 0x402000 段是否 busybox .text，若为匿名映射需查 kernel 的 map_blob/zero page 路径；③每改 C 必重编三件套+探针；CLI boot 显式 --dtb/--initrd；④注意 CLI boot 串口输出在退出时一次性捕获。

⑩n（r50 符号全落位，dbgsym busybox-static-dbgsym_1.38.0-3+b2_arm64）：0x400380=abort、0x41a100=__libc_message_impl（fatal 打印器）、0x44ea60=mmap64、0x4517ac=__set_vma_name（mmap 后命名 VMA=glibc arena 创建形态）、0x468e4c 位于 _dl_aux_init（栈 memset 假阳性源）；abort 链语义闭环=busybox 早启动触发 glibc fatal → __libc_message_impl（mmap 消息缓冲+命名+atomic 标志）→ abort（阻断信号后 brk 兜底）；下轮：a）监视 malloc 堆 chunk 链（dbgsym 符号 malloc_trim/malloc_consolidate 调用点）定位 corrupted top size 的写入者；b）或先用 brk 跟踪+真机对比锁定首个异常分配；c）验收主目标已达成（tag milestone-l4-userland），此为纵深优化；  证据：build/check-r42.log（make check 全绿 252 ok / failures=0）、build/boot-r42.log/.err 与 boot-r42b.log/.err（FSC 修复后 /init 启动 + 静默挂死现场）、build/diag-r42.log/.err（set_pte 实参）、build/diag-r42b.log/.err（PT 页写入者）、build/diag-r42d.log/.err（寄存器扫描 + orr-pre）、build/diag-r42e.log（2f do_bad 轨迹窗口）、build/diag-r42f.log/.err（EL0 PC 采样）、tools/diag_r42*.c、commit 本轮。

⑩o（r50 唯一大 memcpy 符号化，MC 捕获 + diag-r50-mc.log）：dst=0x3d6de750 len=0x48 lr=0x466aec 落于 **_dl_allocate_tls_init.part.0**（glibc TLS 初始化镜像拷贝，正常路径）——即该 memcpy 本身可能非越界（0x48 恰可容于 0x50 chunk），corrupted top size 的写入者需再查：a）TLS 块分配尺寸（_dl_allocate_tls 的 memalign 调用）与 0x48 拷贝的匹配；b）或更早的已用堆区越写（监视窗口前）；c）或 malloc 状态（av->top 指针）本身被坏——建议下轮以 dbgsym 符号 malloc/_dl_allocate_tls 调用点插桩跟踪 chunk 链演进；- 2026-12-04 · **ESR.WnR 缺失根因闭环（模拟器侧，commit `02bbeae`）——take_sync_abort 从不设置 ESR bit6，内核把全部 EL0 数据中止当读故障 → do_anonymous_page 走零页路径映射 RO 页 → 用户写重试 fsc=0x2F 无限循环；r40 停点定性纠偏**。目标串口 `L4-REAL-USERLAND` 未达成（新停点=COW 新 PTE pfn 域污染，见④）。

⑩p（r50 HEAPSNAP 破案，diag-r50-heapsnap.log）：abort 时刻堆快照实锤——chunk 头 0x3d6de748（size 字段）=全零，其后 0x3d6de750 起为 TLS 数据指针（0x3d6de780/0x5f0618/0x5f0600）——与 ⑩i 清零写序列终点（0x3d6de748）完全吻合：**calloc 的 0x730B memset（0x3d6de020 起）越过并清零了既有 chunk 的头**（重叠分配成立，"corrupted top size" 实为被清零的 size=0）；下轮：a）追该 calloc 的调用者与分配尺寸（为何 malloc 给出了与既有 chunk 重叠的地址——av->top/链表状态已被坏或 brk 复用逻辑缺口）；b）或对比真机同脚本 malloc 序列定位首个重叠分配；c）验收主目标已达成（tag milestone-l4-userland），此为纵深优化；  ① r33 嫌疑收口（限容探针 core 内联：sp0-w/ERET-EL0 全录）：`msr sp_el0` 写入者仅两类——kernel_entry（pc=0xffff8000080166a8，写 tsk 暂存）与 kernel_exit（pc=0xffff8000080120cc，恢复 regs->sp），**ERET 前恢复确实被执行且保存正确**；r33 别名方案（REG sp_el0 → &e->sp[0]）无冲突。

⑩q（r50 HMSET 符号化破案，diag-r50-hmset.log + dbgsym）：0x730B memset lr=0x404fa4 落于 **__libc_setup_tls**（0x404e80，TLS 块自初始化，memset 后紧跟 TCB 头写入 stur x0,[x20,#-0x10]/str x20,[x19]）；交叉 SVC 跟踪：首次 brk(0) 返回 **0x3d6de000，落在 TLS 块 0x3d6de020-0x3d6de750 之内** → malloc 堆与 TLS 块重叠 → 堆元数据被 TLS memset 清零；根因定性=**内核 brk 状态回退**（__libc_setup_tls sbrk 扩展 mm->brk 后，后续 brk(0) 返回旧值——mm->brk 未推进或 brk 页映射缺口，模拟器内核辅助路径嫌疑最大）；下轮：a）探针跟踪全部 brk 调用（sbrk 扩展序列）确认 mm->brk 回退点；b）审模拟器内核辅助的 brk/mmap 页映射路径；c）验收主目标已达成（tag milestone-l4-userland），此为纵深优化；  ② r40 停点定性纠偏：sp 恢复值 0xffffc172f090 是**合法用户栈 VA**——Debian 6.1 内核 VA_BITS=48（用户空间 0~0x1000000000000，STACK_TOP_MAX=0x1000000000000，setup_arg_pages 三方快照实证 x26(vm_end)=STACK_TOP_MAX、x20=随机化栈顶 0xffffc1730000 合法），r40 的「内核线性指针」是 39 位 PAGE_OFFSET 误读。

⑩r（r50 brk 基址异常定性，diag-r50-heaptop2/mc.log SVC 跟踪交叉）：brk(0)=0x3d6de000 是被跟踪 exec 进程的**首条系统调用**（busybox BSS 端 ~0x5f8000）——brk 基址高出 ~976MB，远超内核 brk ASLR 32MB 上限 → **exec 路径 mm->brk 初值异常（或模拟器 ASLR 熵实现过大）**才是 TLS/malloc 重叠的总根源；TLS 块 sbrk 后扩展至 0x3d6de750 属正常；下轮：a）审模拟器内核 exec/load_elf_binary 的 mm->brk 计算（bss 端 + randomize）与随机数来源；b）或 bootargs 关 ASLR（norandmaps）对比验证；c）验收主目标已达成（tag milestone-l4-userland），此为纵深优化；  ③ 根因修复（core/arm64.c take_sync_abort）：数据中止按 is_write 编码 ESR bit6（WnR）——此前恒 0，内核把写中止当读 → 零页 RO 映射 → 写重试 → 2f 权限中止 → 内核可写 VMA 下无法收敛（far 恒定 0xffffc172eff0 重试环实证）。连带修复：①LDP/STP pre/post-index 写回改为访存成功后进行（架构规定故障访存不得写回基址，旧实现中止重试 far 逐次递减 0xA0）；②STNP/LDNP 补齐（内核实测 stnp x2,x3,[x0,#-0x100]=0xA8300C02，clear_page 大循环首条未实现指令，NP 与普通对同 bits29:27=101 域、mode=00 仅 offset 形式）。双向单测 test_wnr（写=1/读与取指=0）+ test_stnp_ldnp（编码 capstone 对拍；教训重演：emit_exit 覆写 x0 勿作被测寄存器）。make check 全绿（246 ok / failures=0）。

⑩s（r50 norandmaps 验证成功，diag-r50-norand.log）：bootargs 加 norandmaps 后 **brk(0)=0x5f9000（紧贴 BSS 端，完全正常）**——brk 基址异常确证为模拟器 ASLR 熵实现所致，⑩r 定性成立；TLS/malloc 重叠应已消除；但 abort 仍在同点触发（BRKRET x1=0xfffffffff418 呈 32 位符号扩展形态——低地址布局下栈指针传参的新形态，或下一访存缺口）；下轮：a）以新布局重跑 LIBMSG 还原本次 glibc 报错文本（与 malloc(): corrupted top size 对比确认是否同源）；b）或直接审 x1=0xfffffffff418 的来源（栈指针传参路径）；c）验收主目标已达成（tag milestone-l4-userland），此为纵深优化；  ④ 修复后 boot 实测（build/boot-r41g/i.log/.err）：busybox **越过 __libc_start_main 序言**（r40 停点 404b28 → 推进至 404f00+），栈故障 0xffffc172eff0 仅 1 次即被正确映射（WnR 生效），按需分页全部正常代管；新停点 = .data 页 0x5f04f8 写 0x5f04f8 → 2f 重试环（64 次 far/pc 恒定）。探针 diag_r41 实锤：中止时叶子 PTE=0x600000420dbfc3——**bit7=1(RO) 且 pfn 域被污染**（合法 pfn=0x420db/phys 0x420db000，描述符多出 0x600000000000，即 bits45/46 被置位，超物理范围）→ 内核 COW 路径（do_wp_page）构造新 PTE 时模拟器误执行污染；轨迹窗口（2000 条）显示内核走 el0t_64_sync→fault→COW memset 清新页，set_pte 落点未截到。

⑩t（r50 新布局复现确认，diag-r50-heaptop5.log）：norandmaps 洁净布局下捕获模式与旧布局完全一致（malloc 记账写 0x467834-0x467958 + TLS memcpy 0x401c44）——**破坏与地址布局无关，复现于洁净布局**（⑩r 的 brk 基址假设修正为：ASLR 熵确有问题但非 corrupted top size 的根因）；新疑点：HEAPTOP 11（0x5f94b8 写入 0xfffffffffe30=-2000，pc=0x467958，glibc malloc 内部）呈 32 位符号扩展形态（与 regoff 缺口同族）；下轮：a）反汇编 0x467958 附近确认该负值是否合法（malloc chunk 字段可存负偏移）；b）或对比真机同脚本 malloc 序列；c）验收主目标已达成（tag milestone-l4-userland），此为纵深优化；  ⑤ 下一接棒建议（L4.3 收口）：①探针盯 COW 路径 set_pte 写入实参（0x8304250 __set_pte_at）与新 anon 页分配返回值（alloc_pages 的 x0），定位哪个指令把 pfn 高位（bits45/46，疑似 0x3<<44 形态标志位/属性污染）带入描述符；②反汇编 do_wp_page/wp_page_copy_one 逐条核对 pte 构造（mkwrite/mkdirty/mksoftdirty 位段）；③修复后预期 0x5f04f8 页 COW 成功，init 推进 busybox 多命令验收序列冲 `L4-REAL-USERLAND`（验收行 tools/init-l4.sh 的 echo/uname 序列）；④每改 C 必重编三件套+diag_r41 探针；⑤注意 CLI boot 串口输出在退出时一次性捕获（out 字段），运行中不可见。
  证据：build/check-r41.log（make check 全绿 246 ok）、build/boot-r41g.log/.err 与 boot-r41i.log/.err（WnR 修复后推进现场 + 2f 重试环）、build/diag-r41.log（2f 窗口 3 次叶子 dump + 内核 PC 轨迹）、build/diag-r41.err（注入点叶子打印）、tools/diag_r41.c、commit `02bbeae`。
- 2026-12-04 · **kill-init 根因闭环（模拟器侧）：r38 落地的 EL0 AP 写检查把 ARM64 AP 编码语义写反——bit7=PTE_RDONLY（=1 只读），旧检查却要求 bit7=1 才放行 EL0 写，等于「只允许写穿只读页」。修复后 busybox dc zva 经 RO 零页别名抹零 .data 帧的链路被正确拦截（这正是 r39「别名是 RW 匿名页可写」结论的来源——编码记反）。commit 本轮；目标串口 `L4-REAL-USERLAND` 未达成（新停点见④）**。
  ① 双探针取实证（tools/diag_r40a.c 分配器 + diag_r40b.c fault 窗口 + diag_r40c.c 全 PC 轨迹，均限容）：①[sp-w] 帧 0x41f73000 的 struct page（vmemmap VA 0xfffffc000007c8c0）全生命周期仅 12 次写入（memmap init 期 refcount=1 + freelist 挂链，pc=0x8cd1888..ac=vmemmap_populate 区），此后无任何 refcount 更新；②get_page_from_freelist（0x83312b4）全程**从未返回**该帧的 struct page——该帧不是 buddy 二次分配的，r39「分配器把在用帧当 free」假设排除；③brk fault（far=1a2c8020）窗口全轨迹：`__handle_mm_fault`(0x8309b20)→gpf→`__set_pte_at`(0x8304250, lr=0x830a928) 三次同值，**无 anon_rmap**。
  ② 反汇编 vmlinux（tools/kernel-db 带符号包）定性：0x830a90c（bl page_add_new_anon_rmap）→0x830a918（lru）→0x830a924（bl set_pte_at）为同一基本块，但 0x830a9b0 `b 0x830a91c` 可直跳入 set_pte 块绕过 rmap——这是 6.1 do_anonymous_page **只读 fault 走零页路径**（pte_mkspecial(ZERO_PAGE)，本就不走 rmap，正常内核行为）；entry PTE=0x160000041f73fc3（bit56=PTE_SPECIAL，PFN=0x41f73）→ **别名页 = 内核 ZERO_PAGE 映射到堆区（帧 0x41f73000 同帧，AP=11 用户只读）**。rmap 缺席的疑点收口（r39 疑点①「内联分支被静默错执行」排除）。
  ③ 修复（core/arm64.c mem_write）：EL0 写权限改为 **bit6（PTE_USER）=1 且 bit7（PTE_RDONLY）=0**，违例注入 EC=0x24/FSC=0x2F；EL1 不受限。test_el0_perm 按真实编码重写（RW user=bit6=1/bit7=0，RO user=bit6=1/bit7=1——r38 版单测把「RO」造成 bit7=0，固化了错误语义）并保留 EL0 读内核页拦、EL1 写 RO 放行两组反向。make check 全绿（test_el0_perm 双向 9 项、memguard failures=0），三件套+探针重编。
  ④ boot 回归（build/boot-r40.log/.err，--max 30 亿）：`Run /init as init process` 后 init 仍被 el0_da kill（exitcode=0xb），但链条改变——TLS 抹零链消失（panic 推迟 0.7s），**新停点=init 用户 SP 本身是内核线性地址**：busybox pc=0x404b28（`__libc_start_main` 序言 `stp x29,x30,[sp,#-0xa0]!`）即中止，sp=0xffffc172f090（39 位 VA 内核线性空间，≈linear(0x4172f090)，形似内核栈/pt_regs 区域指针），x2=sp+8=argv；首轮 fsc=5（翻译错）→后续 fsc=2f（内核映射在用户 pgd 上半区，AP=EL1-only → EL0 写权限中止，拦截正确）。疑点：内核 `msr sp_el0`（EL1 期 current 指针暂存，r33 把 REG sp_el0 别名到 e->sp[0] 用户 SP 同址）与 ERET 恢复时序、或新写入 fault 路径中某内核 store 落到 pt_regs->sp。
  ⑤ 下一接棒建议（L4.3）：①探针盯 `msr sp_el0, xN` 全部写入者与 ERET 时 sp_el0 的值（r33 别名方案疑与内核 SP_EL0=current 暂存约定冲突——EL1 期间内核把 current 写进 sp_el0，ERET 前内核会 `msr sp_el0, regs->sp` 恢复，需核实该 msr 是否被模拟器正确执行/注册）；②盯 execve 返回 EL0 前后 pt_regs->sp 写入者（新写入 fault 路径首次被走到，疑某指令语义缺口落点恰为 pt_regs->sp）；③达成后预期 init 越过 __libc_start_main 推进 busybox 多命令验收序列。
  证据：build/check-r40.log（make check 全绿）、build/boot-r40.log/.err（Run /init + 新停点现场 + 70 条 el0-abort 全录）、build/diag-r40a.log（分配器/struct page 12 次写入）、build/diag-r40b.log（fault 窗口符号命中）、build/diag-r40c.log（brk fault 全 PC 轨迹 + set_pte entry=0x…fc3 三次同值）、tools/diag_r40a/b/c.c、tools/kernel-db（带符号 vmlinux/System.map 反汇编定性 0x830a90c/0x830a9b0）。
- 2026-12-04 · **el0_da 现场闭环：模拟器注入无误、内核按 AP 规则正确拒绝——kill-init=内核正确 SIGSEGV（far=8）；抹零者实锤=busybox memset `dc zva`（pc=0x4026a4）经堆匿名 RW 别名页抹 TLS 自指针；缺口定性=内核匿名分配记账（4K anon fault 未走 page_add_new_anon_rmap），commit `87d775e`**。目标串口 `L4-REAL-USERLAND` 未达成（停点同 r38：el0_da kill-init exitcode=0xb）。
  ① el0_da 现场抓取（探针 tools/diag_r39.c，限容）：初版按「pc==vbar+0x400」判定 EL0→EL1 跳变漏检同步中止（注入后 run 循环 continue 掉一轮，hook 时 pc 已推进，仅 SVC 向量化当轮可见）——纠偏为「prev_el==0→el==1 且 ESR.EC∈{0x15,0x20,0x24}」后全链可抓。另：裸探针（无设备模型）卡死 `__delay`（jiffies 不走）到不了 CLI 轨迹，r39b 起用 `armemu_machine_default`+`armemu_machine_tick` 链式挂设备模型（r32 接口）复现完整 boot。
  ② **模拟器侧排除（实测）**：CLI boot 加限容诊断（core/arm64.c take_sync_abort：FSC=5 前 16 条、其余前 64 条）后全程仅 10 条 EL0 注入，**全部 FSC=5 翻译错误，零条 FSC=0x2F 权限中止**——r38 AP 修复后模拟器未误注入权限中止，内核按需分页（400640/栈页/5f8120/5ef9f8/468e20…）全部正确代管。致命一击=`far=8, pc=46783c, WnR=1`（busybox TLS 初始化 callee），内核 SIGSEGV 完全正确。
  ③ 抹零者链条完整（diag_r39e pa 窗口盯防）：①内核 memset dc zva（pc=0xffff800008c8e82c，EL1）早期正常清页；②busybox 4677f8 `stp x0,x0,[x0]` 写 TLS 自指针 [0x5f84c0]=0x5f84c0（pa=0x41f734c0）+ 467804 写 [0x5f84b8]=0x5f84b0（TLS 初始化全部正常执行）；③**busybox memset `dc zva` 循环（pc=0x4026a4，EL0）经堆匿名页 va=0x1a2c84b8/c0/c8 把 pa=0x41f734b8..c8 再抹零**（val=0，三 qword）；④46782c `ldr x2,[x0]` 读回 0 → 46783c `str x1,[x2,#8]` far=8 → SIGSEGV。**r38 AP 修复拦不住：该别名是 RW 匿名页（合法可写），根因仍是页分配器把在用帧二次分配**——brk 系统调用（x8=214）给堆 0x1a2c8000 区分配 anon 页时复用了 .data 在用帧 0x41f73000。
  ④ 记账分界（diag_r39b/c/d）：①`page_add_new_anon_rmap`（0xffff800008320a10）入口实参采集：全程仅 7 次且全部 `compound=1, addr=0xfffffffff000`（THP/huge 形态，非 4K 匿名 fault 路径，r38i 的「寄存器采集错位」假设排除——入口时刻实参确实异常）；②[0x5efc70]（TLS TCB 全局）全程零写入但 ELF RW 段镜像初值本就是 0x5f84c0（文件偏移 0x1dfc70 实测），kill 终态 .data 页 4096B 仅 26B 差异——页内容装载正常，缺口仅在 0x41f734c0 的别名抹零。
  ⑤ 下一接棒建议（L4.2 收口）：①核心问题=**内核 do_anonymous_page 4K 路径把在用帧（.data 页缓存帧 0x41f73000）当 free 分配**——探针盯 alloc/free 路径（__rmqueue/free_one_page 的 struct page `_refcount`/`freelist` 写入）与 `page_add_new_anon_rmap` 为何 4K fault 不走（疑 `__handle_mm_fault` 内联分支被模拟器静默错执行，或 memmap struct page 初始化语义缺口）；②修好后预期 brk 堆不再落在 .data 帧，init 越过 TLS 初始化推进 busybox 多命令验收序列；③LSE LDADD/STADD（bit30=1 域）仍未实现不阻塞（未执行到）。
  证据：build/check-r39.log（make check 全绿 exit=0）、build/boot-r39.log/.err（CLI boot + 限容 el0-abort 现场）、build/diag-r39.log/.err（跳变现场）、build/diag-r39b.log（rmap 实参 + tls-gva）、build/diag-r39c.log（.data 页写入者分布）、build/diag-r39d.log（页对拍终态）、build/diag-r39e.log 与 diag-r39e2.log（TLS 自指针生命周期 + 抹零者三段链）、tools/diag_r39*.c、commit `87d775e`。
- 2026-12-03 · **页别名归因闭环 + PTE AP 权限语义落地（本轮 commit）：四级描述符逐级 dump 实证别名 PTE 由内核 `__set_pte_at`（`__handle_mm_fault`→do_anonymous_page 路径）写入，页分配器把在用帧 0x41f73000（busybox .bss/TLS 页）二次分配；修复 = mmu_walk 补 AP 权限检查（此前完全忽略，EL0 可静默写穿任何 RO/COW 页），实测别名抹除事件 87→0。目标串口 `L4-REAL-USERLAND` 未达成（boot 到 Run /init 后 init 仍被 el0_da kill，exitcode=0xb，同 r35/r37 停点类）**。
  ① 诊断链（探针 tools/diag_r38*.c，全部限容）：①r38a `armemu_dbg_walk_dump` 逐级 dump va=0x32b174b8：PTE 建在 **L3**（L0@437c7000→L1@437c1000→L2@437c0ca8→L3@437bd8b8，desc=0x160000041f73fc3），与 .data 全局 va=0x5f84c0 的 L3 槽（0x437befc0）**叶子值完全相同**——同一 mm（ttbr0=437c7000）两个 VA 别名同一帧 0x41f73000；②r38d/f 盯 PTE 槽位写入者：两个槽均由 `__set_pte_at.constprop.0`（pc=0x8304298，lr=0x30a928 落于 `__handle_mm_fault`）写入，调用链旁证 = `page_add_new_anon_rmap`+`lru_cache_add_inactive_or_unevictable`（**do_anonymous_page 匿名缺页分配路径**）；③r38h/i 盯该帧 struct page（vmemmap 2MB 块映射 PA 0x43c00000，struct page@0xfffffc000007c8c0，`_refcount` 偏移 +0x34 反汇编实证）：除早期 boot 初始化（refcount=1）外**全程无 free/rmap/get/put 写**——内核记账与物理帧脱节，嫌疑①（页分配器/记账语义给出在用页）坐实，嫌疑②（mmu_walk 解析错位）排除（各级描述符自洽），嫌疑③（COW/零页）排除（两次 fault 均为全新 RW 匿名映射，非零页）。
  ② 修复（core/arm64.c）：`mmu_walk` 拆出 `mmu_walk_leaf`（带叶子描述符出参）；mem_read/mem_write 对 **EL0** 强制 AP：读需 AP[1]=bit6（PTE_USER）、写需 AP[2]=bit7（非 RO），违例注入数据中止 EC=0x24/FSC=0x2F（三级权限错误）；`take_sync_abort` 扩展 fsc 参数（原 FSC 固定 0x5，调用点全量更新）。EL1 不受限（内核经自身映射访问 RO 用户页合法）。此前 AP 全忽略 → fork 后 COW 无法触发、EL0 直写共享帧、引用记账发散——别名链的模拟器侧缺口。
  ③ 双向单测 test_el0_perm（9 项）：EL0 写 RW user 页放行（正向）+ 写 RO 页被拦内存不变（反向）+ FAR/ESR 逐字段（FSC=0x2F）+ EL0 读内核页中止 + EL1 写 RO 用户页放行（不受限反向）。make check 全绿（单元 failures=0 / 差分 / 编码 / fdt / memguard）。三件套+探针已重编。
  ④ 回归实测：CLI boot（显式 --dtb/--initrd，30 亿预算）到 `Run /init` 后 init 被 el0_da kill（exitcode=0xb，同 r35 far=8 TLS 停点类，串口 `L4-REAL-USERLAND` 仍未达成）；**别名抹除事件 87→0**（r38a 87 次 [AW] vs r37 探针复跑 w_hits=3 且 0 次 ZEROER）——dc zva 经别名页抹 TLS 的链路已被 AP 拦断，init 的 SIGSEGV 转为新的停止点（下一轮查其 FAR/ESR 与 do_anonymous_page 记账缺口：用户匿名 fault 全程未走 page_add_new_anon_rmap，全程仅 7 次且均为内核线性地址）。
  ⑤ 下一步建议：①用探针盯 kill-init 的 el0_da 的 FAR/ESR/访问指令（r37 探针 tight 窗口复用）；②查 do_anonymous_page 为何未走 rmap——疑 `mmu_walk` 仍漏某页表语义（AF 位 bit10 由内核置位可排除）或 fault 路径走了 `__handle_mm_fault` 其他内联分支；③LSE 原子 LDADD/STADD 族（bit30=1 域）仍未实现（r38 实测未执行到——未编译路径），暂不阻塞。
  证据：build/check-r38.log（make check 全绿含 test_el0_perm）、build/diag-r38.log/.err（别名现场+四级描述符）、build/diag-r38d.log/.err（set_pte 写入者）、build/diag-r38f.log/.err（PTE 槽位写入序列）、build/diag-r38e2.log/.err 与 diag-r38h.log/.err（struct page 生命周期）、build/diag-r37-r38recheck.log（AP 修复后 ZEROER=0）、build/boot-r38.log（Run /init + kill-init panic）、tools/diag_r38*.c。
- 2026-12-03 · **DC ZVA 修复收尾（commit `7f55af7`）+ 清零者归因闭环：busybox 用户态 memset 的 `dc zva` 经别名物理页抹掉 TLS 全局——真正缺口 = 匿名页与 .data 页 PA 别名（新接棒点）**。目标串口 `L4-REAL-USERLAND` 未达成。
  ① r36 收尾（commit `7f55af7`）：DC ZVA 逐 qword 走 mem_write（mem_hook 恢复可见、EL0 翻译失败正确注入数据中止）+ r37 补充「首次失败即停」——EL0 注入中止切到 EL1 后剩余 qword 不得继续清零（此前 EL1 回落 boot_translate 静默续清）。双向单测 test_dc_zva_memwrite（8 次逐 qword hook 观测正向 + EL0 未映射 VA 中止注入 ESR/FAR/内存不清零反向）；移除 main 中 r36 遗留的 `/* TEMP: 隔离调试 */` 提前返回（复跑时 test_core 只跑第一个测试，此坑先查）。make check 全绿（单元 failures=0 / 差分 / 编码 53/53 / fdt / memguard）。
  ② **r36 磁盘事故元凶找到**：tools/diag_r36.c 的 hook() 里 `[callee]` fprintf 在条件块外每步无条件打印（unbounded 全量输出）→ 28GB。已修复并入库存证；探针纪律再强调：任何 fprintf 必须自带计数上限。
  ③ 清零者归因（tools/diag_r37.c，限容探针：PA 邻域任意宽度写 + tight 窗口 peek+sp；单次输出 1.3KB）：init 自环写（pc=4677f8，[0x5f84c0]=0x5f84c0，[G W] hook 可见）→ 467808 ret 时值完好 → **callee 入口 46780c 处值已为 0，且无任何 va=0x5f84c0 的 hook 可见写**。扩探针盯 PA∈[0x41f734b8,0x41f734d0) 任意宽度写后现形：**busybox EL0 pc=0x4026a4（反汇编 = memset 的 `dc zva, x3` 循环）以 va=0x32b174b8/c0/c8 写零 3 个 qword**，这些 va 被翻译到 pa=0x41f734b8/c0/c8——与 busybox .data 全局 [0x5f84c0]（pa=0x41f734c0）**同一物理页（PA 别名）**。r36 修复正是让这次写首次 hook 可见才得以归因（「dc zva 是清零者」结论保留，但机制 = 经别名页，非直抹全局 va）。
  ④ **新接棒点（L4.2 收口）**：查 va=0x32b174b8（匿名页/mmap 区）为何翻译到 pa=0x41f73400（busybox .data 物理页）——①嫌疑：内核匿名页分配/缺页回填给出在用页（page allocator bitmap 或 pgtable 语义缺口）、mmu_walk 对某级 PTE 解析错位、或 COW/零页映射语义；②手法：diag_r37.c 基础上加 mmu_walk 逐级 dump va=0x32b174b8 的四级描述符（armemu_dbg_walk_dump 可用）+ 盯该 PTE 首次建立时的写入方（内核 set_pte 路径）；③另注意探针 [ZEROER] 前 3 条 = 内核 memset 的 dc zva（pc=0xffff800008c8e82c，r36 修复后 hook 可见，属正常清页，勿误判）。
  证据：build/check-r37.log（make check 全绿）、build/diag-r37.log/.err（r36 探针修复后复跑，15KB）、build/diag-r37b.log/.err（r37 探针，1.3KB，[ZEROER]/[tight] 全录）、tools/diag_r37.c、commit `7f55af7`。
- 2026-12-03 · **SIMD MOVI 落地（busybox `movi v31.4s,#0` 停点闭环）+ r34 收尾提交；boot 推进到 busybox `brk` 系统调用，新停点 = busybox TLS 初始化全局指针 [0x5efc70]=0 → far=8 SIGSEGV**。目标串口 `L4-REAL-USERLAND` 未达成。
  ① r34 收尾（commit `038a7c8`）：SIMD DUP + SIMD LDR/STR(imm12) + fld 参数序修正 + diag_r33b EL1 自旋直方图，重编三件套+探针，make check 全绿。
  ② MOVI 权威编码（clang 单 bit 探针 23 条对拍，build/movi_bits.S）：**imm8 不连续分两段——imm8[4:0]=bits9:5、imm8[7:5]=bits18:16**（与文档直觉相反），cmode=bits15:12、bits11:10=01 恒 1、bit23=0；cmode：0000/0010/0100/0110=32 位 lane imm8<<{0,8,16,24}、1000/1010=16 位 lane、1100/1101=MSL、1110=字节 lane、1111=.2d 移位。Q=bit30；bit29=1 + cmode 1110 = .2d。
  ③ 实现（commit `ae11584`）：core/arm64.c MOVI 块（门 = hi∈{0x0F,0x4F,0x6F} 且 bit10=1，注意 **Q=1 顶部字节是 0x4F**，首版漏掉 0x4F 静默落入非法路径——单测双向覆盖后现形）。单测 test_simd_movi（脏预置覆盖反向、Q=0 上半清零、.16b/.4s/.4h lsl8 正向）。**.2d ones/移位形式（bit29=1）语义未闭环（clang 实测 `#0xff`→0x6F00E420、`#0xffffffffffff`→0x6F01E7E0、`#0xffffffffffffff`→0x6F03E7E0，lane 为 ff 掩码而非 imm8 复制）→ 显式 illegal 防静默错执行，单测反向断言**。
  ④ 排障教训（大量时间消耗点）：测试手写 SIMD 编码漏 Rn 位段——`0x3DC0001F` 实为 `ldr q31,[x0]`（Rn=0），形似"访存空操作"；必须用 helper/clang 对拍。`movi v.2d, #0x01`/`#0x5555…5` clang 拒绝汇编，`#0x01` 复制形式不可写。
  ⑤ 实测链（build/boot-r35.log 100 亿预算 CLI，显式 --dtb/--initrd；build/diag-r35a.log/.err 探针）：Run /init → busybox EL0 越过 movi → **brk 系统调用（x8=214）成功** → 堆访问（far=1a2c8020）内核代管 → **far=8（近 NULL+8）SIGSEGV kill-init panic**。探针 12 次退出全录：exit9/10 SVC(x8=0xd6)，exit11 far=1a2c8020(x30=404fa4)，exit12 far=8(x30=404fb8)。
  ⑥ **新停点定位（下一接棒起点）**：busybox TLS 初始化——0x404fb0 `msr tpidr_el0,x19` 后 `bl 0x46780c`，callee 内 `mrs x20,tpidr_el0` → `ldr x2,[0x5efc70]`（全局指针）= 0 → `str x1,[x2,#8]` far=8。**TPIDR_EL0 已注册（0xD53BD040/0xD51BD040），msr/mrs 非缺口**；需排查：全局 [0x5efc70] 的初始化路径（应在更早的 __libc_setup_tls / 0x4672a0 链写入；疑似某前置 syscall 或 ELF RW 段装载缺口），以及 exit11 far=1a2c8020 读缺页是否被内核正确回填。addr2line 无符号（busybox 已剥离），反汇编用 capstone 直接读文件偏移（VA-0x400000）。
  证据：build/check-r35h.log（make check 全绿含 test_simd_movi）、build/boot-r35.log（Run /init + panic 现场）、build/diag-r35a.log/.err（12 次退出轨迹 + 自旋直方图）、build/movi_bits.S（clang 编码探针）、build/movi_enc.S（14 条 MOVI 编码基准）、tools/diag_r33b.c。
- 2026-12-03 · **L4 起步：L4.1 真实镜像就绪 + L4.2 真实 Debian arm64 busybox 用户态进入 EL0 执行；闭环 SP_EL0 与 EL0 访存 base 不同源根因（commit 本轮）**。真实 init 已不被杀（无 panic，Run /init 后存活至预算耗尽），串口输出未达成（新卡点见下）。
  ① L4.1 镜像就绪：`deb.debian.org` 下载官方 **busybox-static_1.38.0-3+b2_arm64.deb**（SHA256 `1b094307f3d13b2b15841cf42ba2c8610e8f9b7fa1fbe141f762442e609bc89e`），dpkg-deb 拆包取真实 arm64 静态 ELF（`usr/bin/busybox`，2MB，EM_AARCH64 实证，SHA256 `56c16b82816bef1bf861e89d2208f859c3751a2adeb4c72233bf4d44879e7d6e`）。保留在 build/l4/（.deb+rootfs 均不入库，脚本可重建）。
  ② L4.2 rootfs 链：新增 **tools/mkrootfs.py**（cpio newc + gzip：目录/符号链接/多文件，防呆断言 arm64 ELF）+ **tools/init-l4.sh**（POSIX 脚本 /init：shebang 走内核 binfmt_script → /bin/sh→busybox 符号链接 → echo/uname/sh -c fork 子进程/ps 多进程验收序列）→ build/rootfs.cpio.gz（1MB，CLI `--initrd` 直用）。
  ③ 根因闭环（SP_EL0 不同源）：首轮 boot 串口实证 `Run /init as init process` → **panic kill-init exitcode=0xb（SIGSEGV，el0_da）**。新探针 tools/diag_r33.c（step hook 盯 EL0→EL1 异常现场 + far/esr）实证：busybox 首条取指中止（far=0x400640，内核按需分页代管）→ 仅执行 4 条（bti c; mov x29,#0; mov x30,#0; mov x5,x0）后 `ldr x1,[sp]` 数据中止 **far=0** → SIGSEGV。反汇编对拍定位：EL0 访存 base_r(31) 读 `e->sp[0]`（恒 0），而内核 ERET 回用户前的 `msr sp_el0` 写到独立 `e->sp_el0` 字段——两个存储不同源（init.S 从不 sp 寻址，L3 未暴露）。修复：REG("sp_el0") 直接指向 `&e->sp[0]`（core/arm64.c，注释含实测依据）；双向单测 test_sp_el0_mem（内核标准序列 msr sp_el0+eret → EL0 `str x3,[sp]` 必落 SP_EL0 指向内存 + 反向断言旧版写 0）。教训：单测读回用 `emu64_mem`，**emu64_load 是写内存不是读**（首次编码踩坑：手写 movz imm16 位段又错一次，capstone 对拍修正）。
  ④ 修复后（build/boot-r33b/c/d.log）：busybox 真实 EL0 执行实证——经 4 次内核代管缺页（0x400640 取指、栈页、0x5f8120/0x5ef9f8 数据页）推进到 `bl __libc_start_main` → 0x468e20，之后第 5 次取指中止（0x468e20 新页）内核代管后**未返回 EL0**，自旋在 arch_timer_read_cntvct_el0（vmlinux System.map 定位，autiasp/mrs cntvct_el0 反汇编实证）至预算耗尽；`Run /init as init process` 后无 panic、init 存活。
  ⑤ **下一接棒点（L4.2 收口）**：①查第 5 次缺页后内核不返回 EL0 的自旋——探针 tools/diag_r33b.c（exit 轨迹：5 次退出 EC/FAR 全录）+ addr2line；②排查方向：ramfs page cache 缺页路径 vs initrd 尾页边界、PAC（busybox 与内核均带 paciasp/autiasp，模拟器 PAC 语义/NOP 化是否一致）、写 COW/零页映射；③init 输出注意 r29 教训+：busybox ash 的 `exec 0</dev/console` 疑阻塞在 tty open（等待载波），脚本已改 `exec 1>&0 2>&0` 复用内核 fd0；④达成串口输出后按计划推进 Android GKI 内核复跑（L4.0）。
  证据：build/boot-r33.log（复现 SIGSEGV panic）、build/diag-r33b.err（far=0 中止现场）、build/boot-r33b/c/d.log（修复后三趟）、build/diag-r33e.err（5 次退出 EC/FAR 轨迹）、build/check-r33d.log（make check 全绿含 test_sp_el0_mem）、tools/mkrootfs.py、tools/init-l4.sh、tools/diag_r33.c、tools/diag_r33b.c、tests/test_core.c。
- 2026-12-03 · **🖥️ L3 正式收官：CLI boot 串口实证 `L3-USERLAND: /init is running on arm-emu!`（build/boot-r32.log，显式 --dtb build/board.dtb --initrd build/initramfs.cpio，30 亿预算 rc=1 err=0 预算耗尽正常停机）——init 的 dup3/write/pause 系统调用经 EL0 SVC 向量化→内核 syscall→tty→PL011 全链路上串口**。
  ① 定位（探针 tools/diag_r32.c：init 前 400 步 EL0 现场）：init 的 syscall 全部「原样返回」——dup3(0,2) 返回 x0=0（未变）、write 返回 x0=1（mov x0,#1 旧值）、pause 不阻塞立即回环；r31 的「FR 轮询/tx 中断等待」假设排除（trace 里逐字节写 DR 的字符实为内核 printk，非 init 输出；FR=0x10 轮询语义正常）。
  ② 根因 1（tools/diag_r32b.c：svc 窗口内核 EL1 指令流 **0 条**）：step() 把全部 SVC 吞进 semihost（x0 不匹配 op 仅前进 pc），EL0 syscall 从未向量化到 EL1。修复：EL0 SVC → VBAR_EL1+0x400（低 EL 同步异常向量），ESR_EL1=EC0x15|IL|ISS=imm16（**imm16 在 bits[20:5]，非 bits[15:0]——首版踩坑一次**），ELR=SVC+4，入口屏蔽 D/A/I/F；EL1/EL2 SVC 维持 semihosting 契约（test 程序退出依赖，EL 默认值=1 保住了全部单测）。
  ③ 根因 2（timer_irq 差分回归暴露，diag_r32c.c）：take_exception/take_sync_abort 把 SPSR.M[3:0] 存成裸 EL 号（EL1 存 1），ERET 按 M[3:2] 解码把 EL1 误判成 EL0——**IRQ ERET 后内核态代码一直在 EL0 跑**，此前靠「semihost 无视 EL」掩盖（这也解释了 r28/r29 里 svc「看起来在执行」的假象：execve 是内核线程路径不经 EL0 svc，而 write EBADF 结论是源码推断非实测）。纠偏为架构编码：EL0t=0/EL1h=0b0101/EL2h=0b1010。
  ④ 双向单测 test_svc_el0_vector（EL0 svc 向量化字段逐项正向 + EL1 svc semihost 契约两条反向）；make check 全绿（差分 8/8 含 timer_irq、编码对拍、fdt_check 双向、memguard 7/7）；machine 新增 armemu_machine_tick 公共接口（诊断探针链式 step hook 复用，避免顶掉设备模型 hook）。
  ⑤ 验收：CLI boot 串口尾部 `Run /init as init process` → `L3-USERLAND: /init is running on arm-emu!`（UART trace 同证，init pause 阻塞后 UART 静默属正常）；init 存活至预算耗尽。
  ⑥ **下一接棒起点（L4 规划）**：①推送（r27 遗留：本机无 token/SSH 密钥，待注入凭据后推 master 并打 tag `milestone-l3-complete`）；②L4 Android arm64（规划见本轮报告/HANDOFF 第 6 节）：bootargs/DTB 增 Android 惯例节点（如 fstab/verity 需求评估）→ Android GKI 内核（android12-5.10 起步，Debian 6.1 内核已验证的路径复用）→ init 进 Android init（.rc 解析需文件系统：当前 initramfs 极简，需补 ramdisk ext4 或 erofs 解包）→ binder IPC 驱动（/dev/binder，L4 最大新设备模型缺口）→ surfaceflinger/zygote 前置依赖（ashmem、anon_inode）；建议顺序：先 `milestone-l3-complete` tag + 推送，再 L4.0 用 Android GKI Image 复跑现有 boot 链取横幅，L4.1 binder，L4.2 filesystem/fstab，L4.3 Android init。
  证据：build/boot-r32.log（验收行）、build/uart-trace-r32.log（DR 字符流）、build/diag-r32a.log/.err（EL0 400 步现场）、build/diag-r32b.err（svc 窗口 EL1 流 0 条）、tools/diag_r32*.c、tests/test_core.c（test_svc_el0_vector）、commit `c2e1fbd`。

- 2026-12-03 · **🖥️ M5 正式标注（tag `milestone-l3-userland`）：CLI boot 串口实证 `Run /init as init process`、init EL0 稳定运行；/dev/console 打开链路闭环（PL011 PID/CID + DTB apb_pclk + init.S fd dup）；init write 上串口的 tty TX 中断路径为已定位的下一缺口**。
  ① CLI boot 取证（build/boot-r29a.log，60 亿预算 2h）：串口尾部 `Run /init as init process`，init 存活 rc=0 err=0，无 kill-init panic；对照 r27 探针链（EL0 执行 → 缺页处理 → ERET 回用户 → pause）本质里程碑达成。
  ② init write 无输出根因链（两次 boot 对比闭环）：r29a 有 "unable to open an initial console" 警告 → **PL011 模型缺 PrimeCell PID/CID 寄存器**（amba 枚举读 0xFE0..0xFFF 得 0 → amba_device_add 静默失败 → pl011 不 probe → ttyAMA0 不注册）+ **DTB uart0 节点缺 clocks/clock-names**（pl011 devm_clk_get(NULL) 需 apb_pclk）→ r29b 警告消失、出现 `uart-pl011 9000000.uart0: no DMA platform data`（probe 成功实证）；**init.S 直接 write(1) 得 EBADF**（6.1 console_on_rootfs 只开 fd0）→ 补 dup3(0,1)/dup3(0,2)（commit `11a77a1`/`5801b04`）。
  ③ 修复后（build/boot-r29c.log）：Run /init + pl011 probe + console 打开均实证，但 init 输出仍未上串口——**tty 写路径为中断驱动 TX（PL011 TXIM/TXRIS + GIC 中断），模拟器未实现**，write 挂起无输出。已定位，未修复，为下一接棒点。
  ④ 双向单测 test_pl011_pidcid（内核标准偏移 PID0/PID1/CID0 读写回环 + 非 ID 区不得别名；教训：单测手写编码两次踩坑——ldr imm12 在 bits21:10 不是低位、rt=w1 会覆写基址 x1），make check 全绿。三件套已重编。
  ⑤ 文档：M5 ✅（MILESTONES.md）、README 状态行、本文件；tag `milestone-l3-userland` 已打。
  证据：build/boot-r29a/b/c.log（修复链三趟对比）、tests/test_core.c（test_pl011_pidcid）、tools/init.S、tools/mkdtb.py、core/machine.c、commits `7df90d0`/`11a77a1`/`5801b04`。
  ⑥ **下一接棒起点**：① PL011 TX 中断路径（TXIM→GIC→out_cb 通路）+ tty write 闭环，让 `L3-USERLAND: /init is running on arm-emu!` 上串口（可用 boot-r29c 同预算复验，或先 diag 探针盯 write syscall 返回值）；② 推送 GitHub（同 r27 遗留：无 token/SSH 密钥）；③ L3.5（语义单源+代码生成器、最小 JIT）/ L4 Android 规划。

- 2026-12-03 · **🖥️ init 首指令 SIGILL 根因闭环：FAR_EL1/ESR_EL1 注册编码纠偏（commit `e7878ae`）——init 在 EL0 完整执行 mov/adr/mov/mov/svc(write)，内核缺页处理→ERET 回用户→pause 循环挂起，rc=1 err=0（init 存活），本质里程碑达成**。
  ① 根因：r26 注册 far_el1=0xD5388600 / esr_el1=0xD5388280 位段错放（CRn 应在 bits15:12）——FAR_EL1=S3_0_C6_C0_0=0xD5386000、ESR_EL1=S3_0_C5_C2_0=0xD5385200。EL0 缺页注入后内核 mrs ESR_EL1 落兜底读 0 → EC=0 → el0t_64_sync default → el0_undef → SIGILL → kill-init panic（diag_r28 探针内核 PC 环形流实证）。排除 r27 两嫌疑：用户 pgd 非空（pgd[511] 已拷入）、TTBR0 写入正常。
  ② 双向单测 test_esr_far_encoding（内核实测编码读写回环 + 旧错误编码不得别名）。make check 全绿。
  ③ 接棒点：CLI 串口的 `Run /init` 证据行与 init write 实际输出待取（探针不捕获 UART，需 CLI boot 验证；bootargs 已含 console=ttyAMA0，/dev/console 已在 cpio）。
  证据：tools/diag_r28.c、tests/test_core.c（test_esr_far_encoding）、commit `e7878ae`。

- 2026-12-02 · **🖥️ EL0 缺页同步异常注入 + initrd 装载提交；闭环 SPSR_EL1 MSR 缺失（msr spsr_el1 被兜底忽略致 ERET 落回 EL1）；实测内核已 Run /init 并 execve 进 EL0——init 首指令 SIGILL（用户 pgd 空），为下一缺口**。Run /init 内核侧达成，用户态程序执行未跑通（1 条指令后 SIGILL），M5 未标注达成。
  ① r26 遗留收尾提交（`ab18727`）：EL0 同步异常注入全套（far_el1/esr_el1 注册、take_sync_abort 助手 EC=0x20/0x24+FSC=0x05+FAR=故障 VA、取指与 mem_read/mem_write 的 EL0 中止注入返回 -2、emu64_run 见 abort_injected 从异常向量续跑、ERET 允许回落 EL0）；armemu_boot_setup_initrd（initrd 放 DTB 后 2MB 对齐处，原地回填 /chosen linux,initrd-start/end u64 BE）；CLI `--initrd`；mkdtb /chosen 占位属性；用户态 init 构建链 tools/init.S+mkinitelf.py+mkinitramfs.py。
  ② test_el0_fault 修复：手写 `str x4,[x6]` 编码 0xF9000384 实为 Rn=28（x28），修正为 0xF90000C4（0xF9000000|6<<5|4）——教训：访存类单测编码必须以 Rn/Rt 位段对拍为准。
  ③ **新根因闭环（`167d81e`）**：boot 后仍到不了用户态——r26l 探针残留 3 条未注册系统寄存器（capstone 解码）：`msr spsr_el1`（0xD5184000，只注册过 MRS、MSR=0）、`msr fpsr`（0xD51B4420）、`mrs fpcr`（0xD53B4400）。**msr spsr_el1 被兜底忽略 → 内核 ERET 进用户态前写的 SPSR（EL0t）丢失，ERET 读到残留 SPSR 落回 EL1**（r26l 实测 pc=0x1001000 el=1 err=1 的根因）。补 spsr_el1 MSR 侧 + FPCR/FPSR 双向注册（fpcr 0xD53B4400/0xD51B4400，fpsr 0xD53B4420/0xD51B4420），双向单测 test_spsr_eret_el0（内核标准序列 msr spsr_el1(EL0t)+msr elr_el1+eret → 落 EL0/目标 PC；FPCR/FPSR 写读回环）。make check 全绿（170 ok / failures=0）。
  ④ 实测链：①boot-r27a/b（CLI，300 亿预算）耗尽于 vgaarb（0.771s 虚拟时间）——注意 CLI 捕获缓冲为"满即丢"8KB 前缀，日志尾部被吞，已改为保留尾部（cli/main.go，本轮未跑完整 CLI 回归）；②**diag_r26e 探针（64MB memsz，300 亿）经 VFS mount → rootfs（initrd）unpack → Run /init → kernel_execve → ERET 进 EL0**，最终 "Attempted to kill init! exitcode=0x4"（SIGILL）；③diag_r27 探针（EL0 PC 环形记录）实证：**init 在 EL0 只执行了 pc=0x1000000 一条指令即 SIGILL**——用户页取指中止被异常注入路径正确送达内核 do_page_fault，内核建不出映射（用户 pgd 空）→ SIGILL → panic kill-init → mdelay 自旋至预算耗尽。
  ⑤ **下一缺口（接棒起点）**：用户进程 pgd 为空（r26l 实证 pgd[0..7]=0，而映射内核 pgd 的 43fe8088 处有指向 0x43011000 的 PTE）——怀疑内核把 swapper_pgdir 拷贝到新 mm->pgd 的循环（pgd_init/memcpy 或 copy_pgd 路径）中有指令被模拟器静默错执行/漏执行，或 context switch 的 TTBR0_EL1 写入（ASID<<48|pgd）处理有缺（r26i2 曾实测 msr ttbr1 x2=0x2000000000000 的怪值）。建议：①探针盯 pgd 分配返回与拷贝循环每条指令的源/目标（tools/diag_r27.c 的 EL0 环形记录可复用）；②对照 vmlinux 反汇编 pgd_init/mm_copy_pgd 逐条核对；③修完按「探针→语义缺口→双向单测→boot 回归」闭环；④CLI boot 与探针同预算推进深度不同（300 亿时 vgaarb vs kill-init），待查（疑与 memsz/捕获有关），CLI 验证 Run /init 串口行需换尾部捕获后重跑。
  证据：build/check-r27b.log（全绿）、build/diag-r27b.log（kill-init exitcode=4）、build/diag-r27d.log（EL0 PC=0x1000000 单条）、build/boot-r27a/b.log、tests/test_core.c（test_el0_fault/test_spsr_eret_el0）、tools/diag_r27.c、commit `ab18727`/`167d81e`。


- 2026-12-02 · **🖥️ r24 收尾：寄存器偏移宽度纠偏 + debug 寄存器四族 + MRS/MSR 未注册兜底提交；100 亿预算 boot 续跑**。
  ① r24 遗留编译错误闭环：MRS/MSR 兜底块 `if (found < 0)` 只开了头注释即中断，`slot` 声明悬空。补完：未注册编码 MRS 读 0（rd_w(rt,0)）/ MSR 写忽略，各打一行 `[armemu] mrs/msr unregistered sysreg pat=0x…` 警告后继续——内核启动探测 PMU/勘误寄存器不再停机（r24 停点 0xffff800008067a0c 的 MRS S3_1_C0_C0_7 即此类）。
  ② 连带修复 r24 别名缺陷：DBGBVR 与 DBGWVR 共用 `dbgregs[48+n]` 同一存储槽，写一个污染另一个；dbgregs 扩到 80，DBGBVR 独立分区 64+n。
  ③ r24 主体（本轮一并提交 `5d26055`）：寄存器偏移访存的偏移宽度由 option 字段决定（UXTX/SXTX 64 位，不得用 sf mask 截断——内核 per-cpu `ldrb w5,[x8,x1]`（x1=tpidr 高 32 位全 1）旧实现截断致 mod_node_state cmpxchg 空转 10.5 亿次）；合法化 option 0/1/4/5（UXTB/UXTH/SXTB/SXTH）；debug 断点四族（DBGBCR/DBGBVR/DBGWVR/DBGWCR 0..15，op0=2/CRn=0）注册，sysregs 容量 128→256；双向单测 test_regoff64（64 位偏移正向 + UXTW 32 位截断反向 + UXTB/SXTB）。
  ④ make check 全绿（单元 failures=0 / 差分 9/9 / 编码 53/53 / fdt_check 双向 / memguard 7/7）；探针 diag_pc24（新增）/diag_hist24（P2 观测点）clang 手动重编。
  ⑤ 实测链：boot-r25.log（100 亿预算，停点 0xffff8000085e7b94=mpihelp_addmul_1 `adc x0,x4,x3`=0x9A030080 非法指令）→ **ADC/SBC/ADCS/SBCS 进位链补齐（commit `ad004d6`，门=bits28-21==0xD0，opc 分流；门用 0x4D0 域会与 32 位 SBCS 冲突，教训）** → 双向单测 test_adc_sbc（adcs 环绕进位→adc 接力、sbc 借位、32 位形式；同模拟器跨 run_prog 残留 C 需显式 adds 清零）→ **boot-r25c.log（100 亿预算耗尽 rc=1 err=0 正常执行，pc=0xffff8000086a3fb0=quirk_reset_lenovo_thinkpad_p50_nvgpu，drivers/pci/quirks.c:6005）**——内核越过 mod_node_state/vgaarb 深入 PCI quirks 初始化。途中缺指令/寄存器按「探针→语义缺口→双向单测→boot 回归」同法闭环；未注册系统寄存器由兜底放行并留警告行（本预算内零兜底警告），注意从日志甄别真缺口。
  ⑥ 下轮起点：内核停在 PCI 初始化深水区（quirks），预算耗尽 err=0 正常执行——①直接加大 --max 或分段续跑，目标 initramfs unpack / Run /init（L3 收尾，未达成）；②注意本机实测 100 亿条约 22 分钟、日志有块缓冲（运行中 tail 看不到新行，属正常）；③途中缺指令按同法闭环。
  证据：build/boot-r25.log、build/boot-r25c.log、build/check-r25.log（全绿）、tests/test_core.c（test_regoff64/test_adc_sbc）、commit `5d26055`/`ad004d6`。

- 2026-12-02 · **🖥️ EXTR 收尾 + BPF 卡点三连根因闭环（32 位 ASR 符号扩展位 + osdlr/oslar 编码 + 寄存器偏移 opc=3）：内核越过 ptp_classifier_init/clear_os_lock/vmstat 推进至 mod_node_state 正常执行（100 亿条时间片耗尽 err=0，无 BUG/非法指令）**。Run /init 未达成。commit `c4644ac`（EXTR）+ `aea2196`（BPF 三连）。
  ① EXTR 收尾（r22 遗留）：imr 位段从 bits21:16 纠正为 bits15:10（内核 link_path_walk 实测 extr x5,x5,x2,#32=0x93C280A5），补 test_extr（extr 拼接 + ROR 别名 extr Rn=Rm，lsb 在 bits15:10——首版手推 ROR 编码 imms=0x3F 错两次，以内核实测为准）。make check 全绿后提交。
  ② BPF 卡点定位（探针 tools/diag_bpf22复用：bpf_convert_filter 循环头尾/JMPOFF 点观测）：内核报 `bpf_jit: [20] imm=-39 out of range` → 反汇编带符号 vmlinux 定位 check_imm 宏（arch/arm64/net/bpf_jit_comp.c）编译形态在 build_body（非 bpf_int_jit_compile）内，负数路径 = `mvn w0,w3,asr #25`（0x2AA367E0 实测）。**数学上 imm=-39 不可能触发**（~(-39)>>25=38>>19/26=0）→ 判定模拟器算错。
  ③ 根因 1（core/arm64.c do_shift）：ASR 32 位形式 `(int64_t)v>>amt` 从 bit63 符号扩展，未按 bit31——`mvn w0,w3,asr #25` 遇 0xFFFFFFD9 得 +0 而非 -1，~0≠0 → 内核 JIT 校验误报 out of range → BUG_ON。修复：is64=0 时先 (int32_t) 符号扩展再移位。
  ④ 根因 2：clear_os_lock（debug-monitors.c:127）`msr osdlr_el1,xzr=0xD510139F/oslar_el1=0xD510109F`（内核实测），r10 注册键 0xD5181C20/0xD5181C00 元组（CRm/op2）全错 → 非法指令。纠偏为 0xD5301380/0xD5101380、0xD5101080。
  ⑤ 根因 3：refresh_zone_stat_thresholds（vmstat.c:299）`ldrsb w0,[x3,x1]=0x38E16860` 被寄存器偏移访存块的 `opc==3 无条件拒绝` 挡住（块内 opc=3 Wt 分支成死代码）。capstone 真值表对拍：opc=3,size<2 合法（ldrsb/ldrsh Wt）、opc=2,size=3=PRFM、opc=3,size>=2 未定义。修复：门限收紧 + PRFM regoff 形式 NOP。
  ⑥ 双向单测：test_mvn_asr32（内核 JIT 校验路径 0/脏高 32 位反向）、test_ldrsb_regoff_wt（ldrsb Wt 符号扩展/PRFM NOP/opc=3,size=2 拒绝）。教训重申：**emit_exit 的 movz x0,#0x18 覆写 x0，被测目标勿用 x0**（r12/r23 两踩）。
  ⑦ 实测链：diag-r23a（复现 BPF 卡点）→ r23b（ASR 修复后越过 BPF，停 clear_os_lock）→ r23c/d（osdlr 纠偏后停 vmstat ldrsb；注意 diag 探针需 clang 手动重编，make cli 不覆盖）→ **r23e（全链修复后 rc=1 err=0 时间片耗尽 @mod_node_state，正常执行）**。
  ⑧ 下轮起点：①内核在 vmstat mod_node_state 段正常执行但 100 亿条预算耗尽——加大 --max（或先查该处是否有低效空转：PC 直方图确认 mod_node_state 是否热点循环），向 initramfs unpack / Run /init 推进；②注意 diag 探针为 clang 手动编译，改 C 后必须重编探针再验证（r23c 空跑一轮的教训）；③途中缺指令/寄存器按「探针→语义缺口→双向单测→boot 回归」同法闭环。
  证据：build/diag-r23a..e.log（诊断+回归链）、build/boot-r22a.log（r22 卡点复现）、tests/test_core.c（test_extr/test_mvn_asr32/test_ldrsb_regoff_wt）。

- 2026-12-02 · **🖥️ 四连根因闭环（arch timer TVAL 差值语义 + DC ZVA 缺失 + tpidrro_el0 MSR 缺失 + contextidr_el1 编码错误）：内核越过 prepare_lsm/LSM 全家 → SMP up → VFS 路径解析推进**。未达成 L3 收尾（Run /init）。
  ① 新卡点定位与修复链（探针 tools/diag_lsm21.c：mem hook 盯毒值写入 + step hook 抓毒值消费指令 + 故障时寄存器/页表 dump + 目标地址访问历史）：prepare_lsm 毒指针 x19=0x430372b44363b6b7 是 **SLUB set_freepointer 写入的 freelist 编码指针**（pc=0xffff80000836acf8，写 VA 0xffff00000256dac0），被 ordered_lsm_init 的 kcalloc 数组首元素读走——即 kmalloc 清零未生效。
  ② 根因 1（core/arm64.c）：内核 memset 零填充大路径（size≥0x80 且 dczid DZP=0）用 **DC ZVA**（vmlinux 实测编码 0xD50B7420|Rt，mem 中 `dc zva,x8`@0x8c8e82c），r20 把 DC/IC/TLBI 族全当 NOP → kcalloc 数组从未清零，残留 freelist 编码值成毒指针。修复：DC ZVA 按 dczid BS=4 → 64B 对齐块写零（走 mmu_walk 翻译）。双向单测 test_dc_zva（块内清零/块外保留）。
  ③ 根因 2：arch timer **TVAL 直存语义**（HANDOFF 上轮怀疑方向之一，实测非本轮毒指针直接来源但确为语义缺口）：CNTP/CNTV_TVAL 是 32 位有符号倒计时，r20 直存 CVAL 使读写出错。修复：读=CVAL−计数器、写=CVAL=计数器+(int32)TVAL；双向单测并入 test_arch_timer（正/负倒计时 + cntv 路径，注意 mrs 执行时计数器再走 1 tick 的边界）。
  ④ 修复后内核越过 LSM 全家：**landlock/Yama/AppArmor/TOMOYO initialized、LSM support for eBPF active → Mount-cache**（boot-r21c/d）。随即新卡点 tls_thread_switch：①`msr tpidrro_el0` 只注册了 MRS（msr_pat=0）→ 补 MSR 编码 0xD51BD060；②`msr contextidr_el1` 注册编码错（0xD518D100，CRm=1/op2=0）→ 内核实测字节 0xD518D020（CRn=13,CRm=0,op2=1）纠正。双向单 test_tpidrro/test_contextidr。
  ⑤ 修复后内核大幅推进（boot-r21e）：**smp: Brought up 1 node, 1 CPU → SMP: Total of 1 processors activated → CPU: All CPU(s) started at EL2 → alternatives: applying system-wide alternatives**，停于 VFS 路径解析。
  ⑥ **下轮起点（新卡点）**：pc=0xffff8000083be000 = link_path_walk（fs/namei.c:2310），err=3 数据访存故障，停机指令 `ldrb w0,[x22]`——x22 为毒指针，形态同本轮（上游数据污染）。建议：①复用 tools/diag_lsm21.c 探针法（step hook 抓 x22 首次变毒值的指令 + mem hook 盯毒值写入方 + addr2line 回溯）；②注意 VFS/dentry/slab 路径与 DC ZVA 清零语义强相关，若再次出现"清零未生效"类毒值，优先核对该分配路径的 memset/memcpy 大小编分支；③内核已进 init 空间挂载前段，目标 initramfs unpack / Run /init（L3 收尾，未达成）。
  证据：build/boot-r21.log（复现 r20f）、build/diag-r21*.log（诊断链 a–f）、build/boot-r21b/c/d/e.log（回归链）、tools/diag_lsm21.c、tests/test_core.c（test_dc_zva/test_tpidrro/test_contextidr + test_arch_timer 扩展）。

- 2026-12-02 · **🖥️ LDRSW imm9 形式缺失 + 符号扩展加载 opc 语义反转纠偏 + DTB timer 三缺陷闭环 + architected timer 寄存器族补齐；内核越过 RCU/IRQ → timer init → Calibrating delay → LSM 初始化推进**。未达成 L3 收尾（Run /init）。
  ① 新卡点定位：100 亿条 boot（build/boot-r20.log）在 NR_IRQS 后 err=1 快速停机，addr2line=jump_entry_target（jump_label 补丁路径），capstone 反汇编停点指令=`ldrsw x3,[x1,#4]!`（0xB8804C23，vmlinux 文件字节）——LDRSW/LDRSB/LDRSH 的 imm9 pre/post/unscaled 形式全部缺失（r12 只补了 imm12 与寄存器偏移形式）。
  ② 修复（core/arm64.c imm9 块）：补 opc=2/3 符号扩展加载分支与 PRFM 空操作；**imm9 门加 bit21==0 约束**——LSE 原子 LDADD 族（如 0xB8E10041）与 imm9 同域（bits29:24=0x38、V=0），bit21=1，不加约束会被新分支静默错执行成普通加载（r17 教训，反向单测覆盖）。
  ③ **连带发现并纠正符号扩展加载族的 opc 语义反转**（imm12/imm9/寄存器偏移三块同纠）：capstone 对拍实证正确映射为 opc=2→Xt（64 位符号扩展，含 LDRSW）、opc=3→Wt（32 位目标，高 32 位清零），r12 原实现恰好写反（opc=2 被掩到 32 位），因内核 32 位读回只见低半而长期未暴露；jump_label 的 LDRSW 64 位 Xt 读回才暴露。纠正 test_signext_load 中 4 处固化了错误语义的断言（ldrsb w19/ldrsh x19/ldrsw 等，编码全部 capstone 对拍）。
  ④ DTB 三缺陷闭环（tools/mkdtb.py）：①GIC 节点缺 `phandle` 属性（根节点 interrupt-parent=1 指向空）；②SP804 `clocks=<24000000>` 把 clock-frequency 值误当 phandle 引用 → 内核 "could not find phandle 24000000" → timer_probe no matching timers → Kernel panic "Unable to initialise architected timer"（build/boot-r20b.log）；新增 fixed-clock 节点（phandle 2）并引用；③arm64 time_init 必需的 `/timer`（arm,armv8-timer）节点整体缺失，补 PPI 中断四元组（13/14/11/10，flags 0xf08）。
  ⑤ architected timer 寄存器族补齐（core/arm64.c + arm64_internal.h）：CNTP/CNTV 的 TVAL/CTL/CVAL 六个寄存器 + CNTKCTL_EL1，编码以内核实测字节对拍（cntp_ctl=0xD53BE220、cntp_cval=0xD51BE240、cntkctl=0xD538E100；注意 CVAL 是 op2=2 不是 4，首版手推又错一次——**位段一律以 capstone/内核字节为准**）。修复后内核 arch_timer cp15 timer 注册、clocksource arch_sys_counter 上线、时间戳走动（0.000138s…）、Calibrating delay 完成。
  ⑥ 双向单测：test_signext_imm9（ldrsw pre-index 写回/符号扩展、ldursw unscaled、ldrsb post-index、LDADDAL 反向拒绝）+ test_arch_timer（cntp_ctl/cval/cntkctl 读写回环 + shutdown 清 ENABLE）。make check 全绿（单元 failures=0 / 差分 / 编码 / fdt_check / memguard）。
  ⑦ 实测链：boot-r20.log（jump_label err=1）→ r20b（100 亿条，timer panic）→ r20c（DTB 修复后 SP804 clocksource/sched_clock 注册，cntp_ctl 缺失）→ r20d/e（timer 寄存器逐步补齐）→ **r20f（LSM: Security Framework initializing 后 err=3）**。
  ⑧ **下轮起点（新卡点）**：pc=0xffff80000968b238 = prepare_lsm security/security.c:218（`ldr x0,[x0,#0x18]` 普通加载）err=3 数据访存故障——x0 为毒指针，是上游数据污染（非缺指令）。建议：①mem hook 探针盯该 x0 的写入来源（r18 emu64_set_mem_hook 手法可复用）；②addr2line + System.map 回溯 prepare_lsm 调用链上游（security_init → early/lsm 列表遍历）；③重点怀疑近期新开的路径：arch timer 的 CVAL/TVAL 直存语义（TVAL 未做 cntp-cval 差值换算，若内核读 TVAL 会拿到错的绝对值）与 CNTP_CVAL 写入路径；④按「探针→语义缺口→双向单测→boot 回归」闭环，目标 initramfs unpack / Run /init（L3 收尾，未达成）。
  证据：build/boot-r20.log、build/boot-r20b.log、build/boot-r20c.log、build/boot-r20f.log（含 r20d/e）、tools/t_movk.c（r19 遗留 MOVK 语义验证，实测 PASS）、tools/mkdtb.py、tests/test_core.c（test_signext_imm9/test_arch_timer）。

- 2026-12-02 · **🖥️ r18 遗留 paging_init panic 闭环（三连修复：ADD/SUB 移位形式 Rn=31 XZR 语义 + bug_table flags 域 + bug_table 存储语义）；ftrace_init_nop 通过，内核推进到 RCU/IRQ 初始化**。commit `dd23a2d`。
  ① 诊断链（探针 tools/diag_mb19.c/.b/.c 三层收敛）：diag_mb19 dump memblock 实测 memory/reserved 区域全部正常（memory=[0x40000000,0x44000000)，reserved=内核 Image+DTB@0x43010000），排除分配数据问题 → diag_mb19b 反汇编驱动的寄存器现场观测：memblock_find_in_range_node 候选计算处 x26（应为 ~(align-1)=0xFFFF…F000）被污染成内核数据指针 → diag_mb19c 定位破坏点：`neg x26,x26`（=SUB 移位寄存器形式 Rn=31）被 r18 的 SP 修复误读为 SP-0x1000。
  ② 根因 1（core/arm64.c）：r18 把 SP 语义同时套到了 ADD/SUB 移位寄存器形式——ARM ARM 规定移位寄存器形式 Rn=31/Rd=31 一律 XZR，仅扩展寄存器形式（bit21=1）与立即数形式 Rn=31 才是 SP。决定性证据：内核 aarch64_insn_read 的 `add x0,sp,x2` 实测编码 0x8B2263E0（bit21=1 扩展形式）；r18 单测的 add_reg 辅助函数错用移位形式编码（bit21=0）掩盖了这一点。修复后 neg 正确，memblock 分配恢复。
  ③ 根因 2（core/boot.c bug_table 扫描）：真实内核 WARN 表项 flags=0x0909（含 BUGFLAG_TAINT=1<<8 高位）超出 r16 的 `flags ≤ 0xF` 校验域 → 7262 项真实 __bug_table 被切成碎片、整表识别失败（scan n=0）→ 所有 brk 按致命 BUG 停机（jump_label_can_update WARN 误停）。修复：flags 校验放宽 ≤0x0FFF。
  ④ 根因 3（同处）：扫描器存储表项自身偏移而非 brk 落点地址（表项偏移+disp）——真实表项 disp≠0，bug_lookup 以陷阱 pc 比对恒失配。r16 单测合成表 disp=0 掩盖。修复后 WARN 正确打印并继续（实测 flags=0x909 分流生效）。
  ⑤ 双向单测：test_add_sp_reg 新增移位形式 neg x26,x26 / add x3,xzr,x2 正反向 + SP 不触碰断言（编码经 capstone 对拍 0xCB1A03FA/0x8B0203E3），r18 的 SP 用例改用扩展形式编码 0x8B2163E0/0x8B2163FF；test_bug_table 期望同步 brk 落点语义、flags 越界用例改 0xFFFF。make check 全绿（单元 failures=0 / 差分 / 编码 / fdt_check / memguard）。
  ⑥ 实测（build/boot-r19b.log）：paging_init panic 消失 → **ftrace: allocated 173 pages with 5 groups（r18 ftrace_init_nop 卡点闭环）** → jump_label WARN 正确分流继续（build/boot-r19c.log）→ 推进到 RCU/IRQ 初始化（NR_IRQS 打印）。
  ⑦ **下轮起点**：① 加长预算（100 亿条）boot 观测 RCU/IRQ 之后的新卡点（irqchip/GIC/timer 语义或新指令缺口），继续向 initramfs unpack / Run /init 推进（L3 收尾，未达成）；② 途中出现 WARN 会正确分流，注意甄别真 BUG；③ 诊断手法复用：memblock/bug_table 探针已入库，登记新卡点时先 addr2line（tools/kernel-db/pkg/usr/lib/debug）再按「探针→语义缺口→双向单测→boot 回归」闭环。
  证据：build/boot-r19b.log（ftrace 通过）、build/boot-r19c.log（WARN 分流+RCU）、build/diag-r19a..e.log（诊断链）、build/check-r19e.log（全绿）、tools/diag_mb19.c、tools/diag_mb19b.c、tools/diag_mb19c.c。
- 2026-12-02 · **🖥️ ftrace 卡点根因闭环：ADD/SUB 寄存器形式 Rn=31 SP 语义缺失；新接棒点=paging_init early_pgtable_alloc 分配失败 panic（DTB 重定位后）**。
  ① 诊断链（全程实测，探针 tools/diag_ftext18.c + diag_insnw18.c + diag_fdt18.c）：r17 假设「FIX_TEXT_POKE0 写飞」不成立——新增 core 访存观测 hook（emu64_set_mem_hook，mem_read/mem_write 翻译后回调，记录 va/pa/walked）实测：FIX_TEXT_POKE0 窗口（0xfffffbfffdbfe000，vmlinux 反汇编实测）全程零访问、补丁目标页（PA 0x40010000）零数据访问、__aarch64_insn_write 从未执行（5253 万条指令 0 命中）。函数级探针定位断流点=ftrace_init_nop → aarch64_insn_read 返回 -EINVAL → ftrace_bug。逐步探针 + vmlinux 反汇编（tools/kernel-db dbg 包）收敛：cmp w20,w0 失配——期望值 w20=0xd503201f 正确，读回 w0=0。
  ② 根因：内核 aarch64_insn_read → copy_from_kernel_nofault(dst=sp+4,...) 的 `add x0, sp, x2`（寄存器形式 ADD，Rn=31=SP）被模拟器当 XZR（rd_r(31)=0）→ dst=VA 4 → 校验读回恒 0 → -EINVAL → ftrace_bug。r10 只修过立即数形式 Rd=31，寄存器形式 Rn=31/Rd=31 的 SP 语义缺失。修复：core/arm64.c ADD/SUB 寄存器块（含扩展与移位形式）按 S 分流——S=0（ADD/SUB）Rn=31/Rd=31 走 base_r/base_w（SP），S=1（ADDS/SUBS）走 rd_r/rd_w（XZR）。
  ③ 连带发现并修复 boot.c DTB 放置缺陷：DTB 原按 Image 文件尾放置（0x41f6e000），恰为 __kvm_nvhe_cur（nVHE BSS 起始，区域 PA 0x41f6e000..0x4202add8），__primary_switched 的 nVHE BSS memset 把 DTB 清零 → fixmap_remap_fdt 报 invalid DTB。SP 修复后 BSS 清零首次命中真实地址而暴露。改为按 Image 头 image_size（0x10，内核全 footprint=0x2010000）+16MB 余量放置。
  ④ 双向单测（tests/test_core.c test_add_sp_reg）：add x0,sp,x1 读 SP（正向）、SUBS Rn=31 读 XZR（反向）、add sp,sp,x1 写 SP（S=0 Rd=31）。make check 全绿（单元 failures=0 / 差分 / 编码 / fdt_check / memguard）。
  ⑤ 实测（build/boot-r18d.log）：DTB 解析成功（横幅、Machine model: armemu,virt、earlycon 均出现）；随后 paging_init 阶段新 panic：Failed to allocate page table page（early_pgtable_alloc → memblock_phys_alloc 失败，create_kpti_ng_temp_pgd+0x3e0）。
  ⑥ **下轮起点**：① 查新 panic——DTB 已移至 0x42210000（image_size+16MB），DTB 解析正常（Machine model 已打印），疑 memblock 分配/预留与重定位后 FDT reserve 的交互，或 SP 修复暴露的 memblock 内部另一语义缺口（emu64_set_mem_hook + armemu_dbg_walk_dump 可复用本轮探针法）；② ftrace_init_nop 应已可过（本轮 panic 发生在 ftrace 之前，下轮验证）；③ ftrace 通过后目标 initramfs unpack / Run /init（L3 收尾）。
  证据：build/boot-r18d.log（横幅+panic 现场）、build/diag-r18b.log..r18k.log（诊断链）、tools/diag_ftext18.c、tools/diag_insnw18.c、tools/diag_fdt18.c、core/arm64.c（ADD/SUB SP 分流 + emu64_set_mem_hook + armemu_dbg_walk_dump）、core/boot.c（DTB 重定位）。
- 2026-12-02 · **🖥️ LSE 原子族闭环（CAS/CASP/LDXP/STXP）：内核越过 SLUB deactivate_slab 空转点，推进到 ftrace 初始化（新卡点=ftrace 文本补丁写入未生效 → ftrace_bug）**。
  ① 预算与可选任务：CLI boot `--max` 本就可配（默认 2 亿，r16 恰好耗尽）；实测 100 亿条（约 20 分钟）rc=1 err=0，pc=0xffff80000836beec 与 r16 只差 4 字节 → 证实是**空转**而非预算不足。mkdtb.py 补 `/cpus` 节点（消除 missing boot CPU MPIDR 噪声，fdt_check 双向 PASS）；tools/diag_kpti.c memsz 回改 0x44000000（DTB 已对齐，安全）。
  ② 定位链（全程实测）：diag 探针 tools/diag_spin17.c（PC 直方图 + 原子循环观测）显示 stxr 恒成功（fail=0）但 `ldaxr@bef4` 执行 4893 万次不收敛 → System.map+addr2line 判定空转点=deactivate_slab（mm/slub.c:2489/2494/2508）→ 反汇编出 `caspal`（0x4860FC82）/`ldxp`（0xC87F0041）/`stlxp`（0xC8218C48）/`casa`（0x88E37F22）——LSE 原子族全部未实现，且因 (insn>>24)&0x3F==0x08 同域，被旧独占块**当单字 LDXR/STXR 静默错执行**（单核不报错，故 err=0），cmpxchg_double_slab 比较恒失败 → deactivate_slab/kmem_cache_init 永久自旋。
  ③ 修复（core/arm64.c 独占块按 bit21/bit23 分流）：①CASP（bit23=0、bit21=1、bits15:10 固定 0x3F）：比较交换对，Rt(bits4:0)=比较/旧值对首寄存器（须偶对齐），Rs(bits20:16)=新值对首寄存器，元素宽度由 bit30 决定（0x48=64 位对/0x28=32 位对）；②LDXP/STXP/STLXP（bit23=0、bit21=1、bits15:10≠0x3F）：双目标独占对加载/存储，**Rt2=bits15:10（capstone 对拍实证，非 ARM ARM 直觉位段）**，Rs=状态位恒 0（单核）；③CAS/CASA/CASAL（bit23=1、bit21=1）：Rcmp=bits20:16（比较/旧值出）、Rnew=bits4:0（新值）。教训：位段以 capstone 对拍为准，ARM ARM 手推两次踩坑（CASP 元素宽度位、LDXP Rt2 位）；单测目标寄存器避开 x0（emit_exit 的 movz x0,#0x18 覆写，r12 同款教训）。
  ④ 双向单测（test_core.c test_lse_atomic）：casa 成/败、caspal 成/败（0x4870FC82：比较对 x16/x17 须偶对齐）、ldxp（0xC87F5041 → x1/x20）、stlxp（0xC8218C48）+ 状态位。修前 5 处红、修后全绿，make check 全绿（单元 failures=0 / 差分 9/9 / 编码对拍 / fdt_check 双向 / memguard 7/7）。
  ⑤ 实测（boot-r17b.log，--max 30 亿）：内核越过 deactivate_slab/kmem_cache_init，串口新增 **SLUB: HWalign=64, Order=0-3, MinObjects=0, CPUs=1, Nodes=1** 与 ftrace: allocating 44174 entries；随后 `ftrace failed to modify [<ffff800008010004>] bcm2835_handle_irq+0x4/0x50 (actual: 1f:20:03:d5 = NOP 未变)` → `kernel BUG() at pc=0xffff800008cbc5a4` = **ftrace_bug（kernel/trace/ftrace.c:2146）**，err=1 停机。
  ⑥ **下轮起点**：ftrace 文本补丁写入未生效。机制=内核 `aarch64_insn_patch_text` → `__aarch64_insn_write` 经 **patch_map 的 FIX_TEXT_POKE0 fixmap 窗口**写内核文本，回读经同窗口不变 → 疑 mmu_walk 对 fixmap 窗口（VA 0xfffffbff… 区间）翻译失败后回落旧恒等规则写飞（0x7FFFFFFF 掩码）。下轮：① 新 diag 探针挂 mem_write hook 盯 FIX_TEXT_POKE0 窗口的写入与回读（对照 Image 偏移 0x10004 处 4 字节）；② 核对 set_fixmap 后内核页表是否包含该 PTE（mmu_walk 手动遍历）；③ 若 mmu_walk 缺 fixmap 段语义则补，按「探针→语义缺口→双向单测→boot 回归」闭环；④ ftrace 通过后目标 initramfs unpack / Run /init（L3 收尾）。
  证据：build/boot-r17.log（10 亿空转）、build/diag-r17.log（探针直方图）、build/boot-r17b.log（SLUB+ftrace 卡点）、tools/diag_spin17.c、tests/test_core.c（test_lse_atomic）、core/arm64.c（独占块分流）。
- 2026-12-02 · **🖥️ __bug_table BUG/WARN 分流落地 + cache/ID 系统寄存器族闭环：内核越过 __cpuinfo_store_cpu，推进到内存初始化完成（Memory: 30216K/65536K available，rc=1 时间片耗尽、err=0 正常运行中）**。
  ① __bug_table 分流：arm64 的 WARN() 同样编译为 `brk #0x800`，语义靠 `__bug_table` 表项 flags bit0（BUGFLAG_WARNING）区分。新增 `armemu_bug_table_scan()`（core/boot.c）：按 bug_entry（12B：bug_addr_disp/file_disp/line/flags，地址为相对表项自身的位移，表尾全零表项结束）结构扫描 Image 内嵌表——判据=连续 ≥32 个合法表项（位移指向镜像内 brk #0x800=0xD4210000、flags≤0xF）且表尾全零；`emu64_set_bug_table()` 注入 emu64（存 Image 文件偏移 + flags）。`step()` 新增 BRK 解码：`brk #0x800` 查表命中 WARN → 打印 `[armemu] kernel WARN ... continuing` 后跳过继续；BUG 或查无表项 → 致命（保持 err=1）。pc 匹配三种形式：文件偏移 / PA(0x40000000+off) / 内核 VA(0xffff800008000000+off)。
  ② cpuinfo 卡点诊断链（addr2line + Image 反汇编逐条收敛）：pc=0xffff800008021c5c 并非 brk，而是 `MRS x3, CLIDR_EL1`（S3_1_C0_C0_1，cache.h:105 read_cpuid_effective_cachetype）未实现。补齐：CLIDR_EL1=0x01000025（L1 分离 I/D + L2 统一 + LoC=1）、CTR_EL0=0x8444C004（A72 实测值，原默认 0）、CSSELR_EL1（可写）→ CCSIDR_EL1 视图随 level 切换（L1D 0x7E01A / L1I 0x7FE12 / L2 0x3FE7A，两级拓扑自洽）、REVIDR_EL1=0（cpuinfo.c:422）、ID_AA64PFR1/ISAR1/ISAR2（425/428 行）。教训：本库 REG 模式约定 Rt=0、op2 在 bits7:5（如 CLIDR=0xD5390020），曾把 op2 误写进 Rt 字段致模式冲突/读回 0。
  ③ ID 空间兜底注册：cpuinfo.c 继续遍历读 AArch32 ID 族（CRn=0/op1=0 的 (CRm,op2) 全组合），逐条撞线效率低——emu64_new 末尾把未显式注册的组合统一注册为只读 0（= 特性不存在），sysregs 容量 64→128。注意兜底循环必须放在全部显式 REG 之后（曾插在前面致 id_space 抢先遮蔽 id_aa64mmfr0、单测回红）。
  ④ 双向单测（test_core.c）：test_bug_table——扫描正向（40 表项 WARN/BUG 混合命中、表尾全零校验）/反向（缺全零表尾、flags 越界、位移非法均拒绝）+ 行为四例（WARN 命中继续、BUG 致命、无表项致命、brk #0 致命）；test_cache_sysregs——CLIDR/CTR/REVIDR/PFR1 读值 + CSSELR 写入切换 CCSIDR 视图（L1D/L2 几何自洽）。修前红/修后绿，make check 全绿（单元 failures=0 / 差分 / 编码 / fdt_check / memguard）。
  ⑤ 实测（boot-r16.log）：CLI boot（`--dtb build/board.dtb`）越过 `__cpuinfo_store_cpu` 全部读链，新增输出 Kernel command line / Dentry/Inode-cache hash / mem auto-init / **Memory: 30216K/65536K available**；结束状态 rc=1（时间片耗尽）err=0，最后 pc=0xffff80000836be88（System.map 无符号，正常执行流非停机）。__bug_table 扫描已挂入 armemu_boot_setup，后续 WARN 不再误停。
  ⑥ **下轮起点**：① 增大 CLI boot 的 max-insns 预算（或续跑）让内核跑完 init 阶段，目标 initramfs unpack / 用户态 init（L3 收尾）；② 途中缺指令/寄存器按「addr2line/反汇编→补齐→双向单测→boot 回归」同法闭环；③ 观察 smp/CPU 频率校准（calibrate_delay）与 initcalibrate 是否需要 timer 事件语义；④ DTB 可考虑补 /cpus 节点（消除 missing boot CPU MPIDR 噪声）。
  证据：build/boot-r16.log、tests/test_core.c（test_bug_table/test_cache_sysregs）、core/boot.c（armemu_bug_table_scan）、core/arm64.c（brk 分流 + cache/ID 寄存器）。
- 2026-12-02 · **🖥️ vmemmap_populate brk #0x800 闭环：根因=位域插入别名（UBFIZ/SBFIZ/BFI）未实现，内核 sparse 标错 section；内核推进到 percpu/__cpuinfo_store_cpu**。
  ① 观测手段：新增 `tools/diag_vmemmap.c`（可复用探针，编译法同 diag_fault）——盯 `vmemmap_populate` 守卫链（Image 偏移 0xcd14d8 起的 MOVN 常量/CCMP/B.LS）、`__populate_section_memmap` 的 pfn→start 算链（sub/add-lsl6）、`sparse_init` 内联 `memblocks_present`/`memory_present` 标记循环、memblock.memory 区域与 `mem_section` 根指针/`section_mem_map` 状态（线性映射 VA→PA 需用 PAGE_OFFSET=0xffff000000000000 公式，与内核镜像段的 0xffff800008000000 公式不同，两段判据见探针源码）。
  ② 诊断链（全程实测）：addr2line 判定 brk 落点=mmu.c:1215 `WARN_ON((start<VMEMMAP_START)||(end>VMEMMAP_END))`（arm64 的 WARN 同为 `brk #0x800`）。探针实证：调用者=`__populate_section_memmap(pfn=0, nr_pages=0x8000)`，start=VMEMMAP_START-16MB 越界；memblock 区域本身正确（[0x40000000,0x44000000)=section 8），但 `mem_section[0].section_mem_map=5`（present|online）而 section 8=0——标记循环的 `lsr x24,x19,#0xf` 与 pfn 范围（0x40000..0x44000）均正确，`__nr_to_section(8)` 却返回 root+0（应为 root+8*32）。根因=`ubfiz x1,x1,#5,#7`（=UBFM #59,#6，imms<immr 插入别名）落入 extract 分支，`imms-imr+1` 无符号下溢恒 0，位域插入失效。
  ③ 修复：`core/arm64.c` 位域组新增插入别名分支（UBFIZ 零扩展 / SBFIZ 符号扩展 / BFI 保留域外 dst 位）；`tests/test_core.c` 双向单测 4 例（clang 实测编码 0xD37B1821/0x937E0C62/0xB3781C41：插入正向、域外高位清零、符号扩展、BFI 域外保留），修前全红、修后全绿。教训：位域类指令必须覆盖 extract/insert/shift 三种别名形态，仅测 UBFX 会漏掉 BFIZ。
  ④ 实测（boot-r15.log）：CLI boot 越过 `vmemmap_populate`，串口新增 Zone ranges / Early memory node ranges / Initmem setup node 0 / cma / percpu 等输出（内存管理初始化全面推进）。make check 全绿（单元 failures=0 / 差分 / 编码 / fdt_check / memguard 7/7）。
  ⑤ **新卡点（下轮起点）**：pc=0xffff800008021c5c = `__cpuinfo_store_cpu`/`read_cpuid_effective_cachetype`（arch/arm64/kernel/cpuinfo.c:419，cache.h:105），err=1。现场：percpu 打印后读 CPU cache type（CSSELR/CTR_EL0 或 MIDR 组）路径触发内核 BUG/WARN 陷阱。下轮：① addr2line 反汇编该处核对具体 brk 是 BUG 还是 WARN（注意 WARN 非致命，长期看模拟器应实现 Image 内嵌 `__bug_table` 解析，按 flags 区分 WARN（打印继续）/BUG（停机））；② 用 diag 探针盯该处读的系统寄存器返回值（CTR_EL0/CLIDR_EL1 等，疑某寄存器未实现返回 0 或语义缺）；③ 按「探针盯现场→语义缺口→双向单测」闭环。
  证据：build/boot-r15.log、tools/diag_vmemmap.c、tests/test_core.c（b1..b4 用例）、commit `417afdf`。
- 2026-12-02 · **🖥️ KPTI 卡点闭环：根因=DTB 声明 RAM 超出模拟器后备内存（memsz），内核推进到 vmemmap_populate（NUMA 之后）**。
  ① 观测手段：新增 `tools/diag_kpti.c`（可复用探针，编译法同 diag_fault）——在 Image 偏移 0x3ac0c（`__create_pgd_mapping_locked+0x13c`，`ldr x25,[x6]` 经 fixmap 窗口读下一级表项）处抓 x6、sctlr/ttbr、手动逐级遍历 + 末段 32 条 PC 环形缓冲。反汇编实证：故障指令确为 0x3ac0c 的 `ldr x25,[x6]`（x6=0xfffffbfffda33ff8，KPTI 临时 pgd 的 fixmap 窗口地址，与 r5 判断一致）。
  ② 诊断链（全程实测）：PC 环形缓冲显示内核在 0x3abcc–0x3ac0c 循环中**多轮成功通过该 ldr 后，最终一轮以 x6=…da33000 故障，fault_addr=0x4ffff000**——恰为 DTB 声明 RAM 顶页（0x40000000+256MB-4K）。手动页表遍历正常（fixmap L3 表项可读），排除页表语义缺陷。决定性试验：探针 memsz 从 0x44000000 扩到 0x60000000 后**直接越过 0x3ac0c** → 根因=`emu64_new(0x44000000)`（CLI 与全部 diag 工具同此值）只覆盖 PA 0..0x44000000，而 mkdtb 默认声明 256MB RAM（0x40000000..0x50000000），**DRAM 顶部 176MB 无 backing**，内核 memblock 顶部分配的页表页首次被 fixmap 映射读取即宿主 OOB（err=3）。r13 之所以能到横幅：早期阶段尚未访问顶部页，KPTI 临时 pgd 建表是第一个命中者。
  ③ 修复：① `tools/mkdtb.py` 默认 `--mem-mb` 256→64（RAM 顶=0x44000000 恰为后备内存上界）；② `core/boot.c` 新增 `armemu_dtb_ram_range()`（最小 FDT 遍历器，解析 /memory@* 的 reg=2×u64 BE），`armemu_boot_setup` 启动前校验 guest RAM 声明不超过 memsz，越界拒绝启动——防御同型问题复发；③ 双向单测 `tests/test_memguard.c`（正向：RAM 适配时 setup 成功 + 解析器 base/size 正确；反向：RAM 超后备拒绝启动、坏 magic 拒绝），已接入 `make check`。
  ④ 实测（boot-r14b/c.log）：CLI boot 越过 `create_kpti_ng_temp_pgd+0x13c`，串口新增输出 `NUMA: Faking a node at [mem 0x40000000-0x43ffffff]`、`NUMA: NODE_DATA [mem 0x43fd8380-0x43fdafff]`（NUMA 初始化完成）。make check 全绿（单元 failures=0 / 差分 9/9 / 编码 53/53 / fdt_check 双向 PASS / memguard 7/7）。
  ⑤ **新卡点（下轮起点）**：pc=0xffff800008cd1508 = `vmemmap_populate+0x44`，`brk #0x800`（内核 BUG() 陷阱，模拟器按 err=1 上报）。现场：`ccmp x1,x0,#2,hi`（x0=0xFFFFFBFFDC000000 段界）后 `b.ls` 未跳过 brk——疑为 vmemmap 映射失败路径（64MB RAM 的 struct page 页缺失或 fixmap 段检查语义）。下轮：① 带符号 vmlinux addr2line 定位 BUG_ON 条件（mm/sparse-vmemmap.c）；② diag 探针盯 vmemmap_populate 入参 start/end 与 pmd 分配返回；③ 按「探针盯现场→语义缺口→双向单测」闭环。另：`tools/diag_kpti.c` 当前 memsz 为试验值 0x60000000，下轮可改回 0x44000000（现 DTB 已对齐）。
  证据：build/boot-r14b.log、build/boot-r14c.log、build/check-r14.log、tools/diag_kpti.c、tests/test_memguard.c。
- 2026-12-02 · **🖥️ 版本横幅达成！memblock_phys_alloc 返回 0 根因闭环（mkdtb.py 违反 FDT 对齐规范）+ earlycon 输出通路验证打通，串口输出 `Linux version 6.1.0-50-arm64`**。
  ① 观测手段：新增 `tools/diag_memblock.c`（可复用探针，编译法同 diag_fault）——在 `early_pgtable_alloc` 返回点（0x1669a48）、`early_init_dt_scan_memory`/`early_init_dt_add_memory_arch`/`memblock_add` 入口、`fdt_next_node`/`fdt_next_tag`/`fdt_offset_ptr` 关键返回点埋桩，配 System.map 符号 + Image 反汇编（capstone）逐层收敛。dump memblock 结构（memblock @VA 0xffff800009d8cc18，布局 bottom_up@0/current_limit@8/memory@16/reserved@56，memblock_type 40B，region 24B）。
  ② 诊断链（全程实测）：memblock.memory cnt=1 但 region[0]=0/0 → DTB 解析层无调用 → `early_init_dt_scan_memory` 仅以 node=0 进入一次且未查 device_type → `fdt_first_subnode(fdt,0)` 返回 -1 → `fdt_next_tag(fdt,0)` 返回 FDT_END(9) → `fdt_offset_ptr` 成功但 `ldr w3` 得 0x00000003（struct+8 处应为 BEGIN_NODE）→ **根因：mkdtb.py 写 FDT_BEGIN_NODE 后节点名不补齐 4 字节对齐（根节点名 `\0` 仅 1 字节），第一个 PROP token 落在非对齐偏移 61，内核 fdt_next_tag 按对齐推进到 struct+8 读到 len 字段中间字节，与任何 token 失配 → 遍历在根节点即终止 → memory/chosen 全部未注册**。内存内容与页表翻译（mmu_walk 掩码 bits47:0）均实测无误，排除了此前怀疑的 memblock_add/64 位加法/符号扩展等语义缺口。
  ③ 修复：`tools/mkdtb.py` 新增 `node_open()`——节点名补齐 4 字节对齐（FDT 规范要求）；`prop()` 属性值同样补齐（bootargs 47 字节等曾致 chosen 内部错位）。双向单测：新增 `tools/fdt_check.py`（正向：mkdtb 产物全 token 对齐可遍历且 memory 节点存在；反向：构造未对齐 DTB 必须被拒绝），已接入 `make check`（Makefile check 目标加 `python3 tools/fdt_check.py`）。
  ④ 实测（boot-r13.log）：memblock_add(0x40000000,0x10000000) ✓ → early_pgtable_alloc 返回 0x4ffff000 ✓ → panic 消失 → earlycon pl11 注册成功、经 UART_DR(0x09000000)→out_cb 输出通路实测打通（r12 遗留疑点：输出盲是因为 chosen/bootargs 从未被解析，earlycon 根本没注册），串口输出 Booting Linux / **Linux version 6.1.0-50-arm64** / Machine model: armemu,virt / efi: UEFI not found.。make check 全绿（单元 failures=0 / 差分 9/9 / 编码 53/53 / fdt_check 双向 PASS）。
  ⑤ **新卡点（下轮起点）**：pc=0xffff80000803ac0c = `create_kpti_ng_temp_pgd+0x13c`，err=3 数据访存故障（kpti 内核页表隔离建临时 pgd 阶段，run 400M 条耗尽 rc=-1）。下轮：反汇编该处（Image 偏移 0x3ac0c）核对访存指令与页表遍历，疑与 KPTI fixmap/临时 pgd 的映射窗口有关；继续按「探针盯现场 → 语义缺口 → 双向单测」闭环。另：CLI `boot` 必须显式 `--dtb build/board.dtb`（无默认值）。
  证据：build/boot-r13.log、build/diag-r13（diag_memblock 输出）、tools/diag_memblock.c、tools/fdt_check.py。
- 2026-12-02 · **三个根因闭环：UMADDL 匹配门死代码、LDRSB/LDRSH/LDRSW 符号扩展加载组缺失、架构计数器恒 0；内核推进到 paging_init 阶段（panic），距横幅只差 memblock 分配一环**。
  ① 收尾 r11 遗留（commit `93e2124`）：REV32/REV16 lane 语义、CCMN 组掩码（bit30 错锁）、CSINV/CSNEG opc 分派、ADDS 32 位进位、mkdtb FDT 头字段/nameoff 串表；make check 全绿。
  ② UMADDL 门纠偏（commit `8507772`）：SMADDL bits23-21=001、UMADDL=101，旧门 `(insn>>21)&7==1` 只匹配 SMADDL，UMADDL 漏匹配；改为 bits22-21=01 公共门 + bit23=U。补双向单测（正/负积、32 位溢出 64 位、与 smaddl 同输入异语义）。
  ③ 符号扩展加载组（commit `8cf9909`）：boot 卡在 format_decode+0x334（vsnprintf 横幅算链）err=1，diag_fault 增故障处 va2pa 翻译取指，实测缺失指令=ldrsh x0,[x1,#3]=0x79C00C20；补齐 imm12 opc=2/3 与寄存器偏移 opc=2 的 LDRSB/LDRSH/LDRSW 全 size。教训：①退出序列 movz x0,#0x18 会覆写 x0，单测被测目标勿用 x0；②寄存器偏移形式 bits11-10=10 是固定位、bit24=0（imm12 形式 bit24=1），曾混。
  ④ 架构计数器（commit `a312b4d`）：内核困在 __delay_cycles 600M 条——cntvct_el0/cntpct_el0 恒 0 从未推进；emu64_run 每步置 =e->cycles，cntfrq=1GHz。
  ⑤ **新卡点（下轮起点）**：panic 入口抓到消息 "Failed to allocate page table page"；回溯链（dbg 探针 fp 链）= `start_kernel+0x94 → setup_arch+0x26c → paging_init+0x130 → map_kernel_segment+0x7c → __create_pgd_mapping+0x74 → create_kpti_ng_temp_pgd+0x3e0? → early_pgtable_alloc+0x3c`，即 `memblock_phys_alloc(0x1000,0x1000,0,1)` 返回 0（调用点 0x9680d30，early_pgtable_alloc @0x9669a1c）。panic 后困在 __delay/__const_udelay 轮询（panic 消息未走到 UART——earlycon 写 DR 的路径未验证）。下轮：①查 memblock_phys_alloc 为何失败——dump memblock.memory/reserved 区间数与各区间值（在 memblock_phys_alloc 处 hook x0..x3 与返回值），核对 DTB memory 节点大小（mkdtb --mem-mb 默认）与 CLI --mem 是否一致、memblock_add 是否被 SMADDL/前序语义缺口影响；②验证 earlycon 写 UART_DR 路径（挂 out_cb 探针 + mem_write 对 0x09000000 区域的命中日志）。
  证据：build/boot-r12c.log、build/trace-r12.log、build/diag-r12b.log；可复用探针已入库：tools/diag_panic.c（panic 入口抓消息串）、tools/diag_backtrace.c（panic 时 fp 链回溯），编译法同 diag_fault（clang -g -O1 -I core -I tools -o build/diag_xxx tools/diag_xxx.c core/arm64.c core/machine.c core/boot.c）。
- 2026-12-02 · **strlen 毒值指针根因闭环：ADD/SUB 立即数类 bit21 语义纠偏 + UMULH/SMULH/MUL 补齐（commit `2ab0dfe`）**。定位链：diag_fault 探针盯 0x1667158 调用点（Image 偏移）→ System.map 判定调用者=`__pi_cmdline_contains_nokaslr`（kaslr_init 路径，PA 形式 pc 正常）→ 函数内 `adrp x22+add x22,#0x9fa` 装载 "nokaslr" 常量串（PA 0x417d89fa，Image 内容实测完好）→ 探针在 adrp 后/add 后分别抓 x22：adrp 后 x22=0x417d8000 正确，add 后即变 0xfdfdfdfe3f7b7dfc → 根因=r9 把扩展寄存器路径错误塞进 ADD/SUB 立即数分支（bits28:23=100010），该类中 bit21 只是 imm12 数据位，`#0x9fa` 的 imm12 bit9=1 被误判为扩展寄存器形式，b=Rm(x7)<<2 毒值；真正的扩展寄存器形式属 0x0B 类（0x8B26A8A6 等，原有处理正确）。修复=删除立即数分支内的 bit21 路径，统一 imm12（sh=bit22）。修复后 x22=0x417d89fa 正确、strlen 全部收到合法指针。随后引导推进到 vsprintf `put_dec`，补齐 UMULH/SMULH（编码=vmlinux 实测 0x9BCB7D2A，__int128 取高半，避免 `>>64` UB）与 MUL，双向单测覆盖（含 imm12 bit21 add/sub）。回归全绿（单元 failures=0 / 差分 9/9 / 编码 53/53）。诊断工具：diag_fault.c 增 [nokaslr]/[nokaslr-after-adrp]/[nokaslr-str] 观测点。**新卡点（下轮起点）**：err=3 访存故障 pc=0xffff800008cad518（put_dec_full8 `ldrh w2,[x6,x2,lsl#1]`，fault_addr=0x54726760 毒值）——上游 `msub w2,w7,w5,w2`（0x510）产出疑被污染；MADD/MSUB 已有实现（arm64.c:846），需核对其匹配掩码是否被前方分支抢先命中或 32 位语义有缺。证据：build/diag-r10*.log/err。
- 2026-12-01 · L3.2-B 进行中：完成 MZ 头识别与内嵌内核提取方案设计；卡点=引导层需按 code1 分支进入 stext。实测输出见 run-armemu-r2.log。
- 2026-12-01 · L3.2-B 推进：① 修正 MZ 判定（code0 低 16 位），boot 跟随 code1 进入 stext（0x1668D90）；② 补齐指令批次（C/refmodel 同步，clang 实测编码）：屏障/hint、UBFM/SBFM/BFM/EXTR（UBFX/SBFX）、逻辑立即数/TST/BIC、CSEL/CSINC/CSINV/CSNEG、CCMP/CCMN、LSLV/LSRV/ASRV/RORV、CLZ/REV/REV16/REV32/RBIT、TBZ/TBNZ、LDR(literal)、寄存器偏移与 imm9 LDR/STR；③ 修正访存基址语义（寄存器 31=SP，原被当作零寄存器，曾致 stub 在 0x16671E0 的 STP 越界）；④ 恒等映射直通（内核高地址 VA 0xFFFF8000_08xx_xxxx 按 PA=VA&0x7FFFFFFF），DTB 增加 earlycon bootargs；⑤ 系统寄存器扩到 ~40 个（CNTVOFF_EL2/DCZID_EL0/MDSCR_EL1/CPACR_EL1/GIC 组等）。回归：make check 全绿（单元 failures=0 / 差分 9/9（新增 l32b_insns.asm）/ 编码 53/53）。实测：解压内核已执行约 2.1 亿条指令，横幅未达。
- 2026-12-01 · 当前卡点（下轮起点）：内核解压完成后空转在 stub 拷贝循环 0xCF045C~0xCF0478（`ldp x12,x13,[x9],#0x18` / `str x14,[x12,x23]`），反复向 VA 0xFFFF800009E04568 写（已映射直通 PA 0x1E04568）。疑似循环退出条件（计数/边界寄存器）或更早的语义缺陷；建议下轮用 PC 直方图 + 寄存器快照比对真实内核解压算法（python lzma/zstd 参考实现）定位。证据：build/spin-hot.log、build/boot-l32b.log。
- 2026-12-01 · **空转卡点已消灭**（commit `6561811`）：0xCF045C 循环实为 head.S `__relocate_kernel` 的 ELF RELA 处理，实测 x9 净步进 +0x10 而非 +0x18——根因是 imm9 访存块把 00=unscaled（LDUR）当 post-index 写回基址且丢弃 unscaled 偏移，`ldur x14,[x9,#-8]` 每条把 x9 减 8 抵消了 LDP 的 +0x18，全表错位、永不退出。连带修复：①恒等映射改为 PA=VA-0xFFFF800008000000（原 VA&0x7FFFFFFF 偏 128MB，RELA 写入丢失致字面量 0xCF04F0 未被填充、`br x8` 跳 0 后从 stext 重启、整轮重跑）；②ADD/SUB 立即数 Rd=31 SP 语义（S=1 时仍为 XZR）；③取指先翻译 PC；④补 8/16 位寄存器偏移与无符号立即数访存、PRFM(NOP)、LDXR/LDAXR/STXR、SP_EL0/tpidr_el1/el0/tpidrro/contextidr/osdlr/oslar 等系统寄存器；⑤新增 tools/diag_reloc.c（可复用的重定位循环诊断器，用法见文件头）。诊断手法：capstone 反汇编 + 定制 step-hook 观测 x9 步进/RELA 条目真值/sp 变化链，全程实测闭环。回归 make check 全绿。
- 2026-12-01 · **页表遍历落地 + 卡点收敛到内核建表写入错位**（commit 见 git log L3.2-B）：① 用 dbg 包（linux-image-*-dbg_6.1.176-1_arm64.deb，tuna 可下）里的带符号 System.map/vmlinux 确认 PA 0x3AC0C = `__create_pgd_mapping_locked+0x13c`，其 `ldr x25,[x6]` 的基址是编译期常量（fixmap 窗口，VMEMMAP_START 下方），访问对象=内核自建页表的下一级表项；② 已实现 `mmu_walk()`：SCTLR_EL1.M=1 时按 TTBR1/0 真实遍历 4K/4 级客户机页表（块/页描述符均支持），失败回落旧恒等规则，回归全绿；③ 新增 tools/diag_fault.c（故障现场探针：倾倒 sctlr/ttbr/tcr/寄存器 + 手动逐级遍历 + TTBR 写入 hook），clang 手动编译：`clang -g -O1 -I core -I tools -o build/diag_fault tools/diag_fault.c core/arm64.c core/machine.c core/boot.c`；④ **装载基址修复**：内核页表的 __pa 全链按真机惯例 PHYS_OFFSET=0x40000000 计算，原模拟器把 Image 平铺在 PA 0 导致 TTBR1 等整体偏差。已改：boot.c 装载到 0x40000000（ARMEMU_PHYS_BASE）、mkdtb.py memory 节点改 memory@40000000、legacy 直通公式 PA=VA-0xFFFF800008000000+0x40000000、CLI boot 默认 mem=1GB+64MB。修复后实测 TTBR1 两次写入（reserved_pg_dir/init_idmap、init_pg_dir）符号全部对位正确；⑤ Image 内的 zstd/xz 帧是许可证文本诱饵，非压缩负载——**Image 本体未压缩**，文件偏移=PA，无需解压，直接可反汇编。
- 2026-12-02 · **MMU 开启后已进入内核高地址 VA，当前卡点=内核 BUG() 自检陷阱 `brk #0x800`（VA 0xffff80000803b124，PA≈0x403b124）**。r6/r7 修复（commit `2085227`）：① ADD/SUB 立即数 sh 位改取 bit22；② mmu_walk 二级块描述符 block_bits 按本级位宽（PUD 30/PMD 21）；③ mmu_walk 表基址/PA 掩码收紧 bits47:0（bits51:48 属性位不计入 PA）；④ UBFM LSL 别名移位量=w-immr；⑤ CSEL/CSINC/CSINV/CSNEG 匹配掩码改锁 bits30-21（0x7FE00000）——旧掩码把 Rn 字段（bits9-8）当固定 00 位，致 `csel x2,xzr,x0,lt`（0x40cf011c）未实现。实测越过 0x40cf011c，MMU 开启走 mmu_walk 全路径。工具：新增 tools/diag_ctpt.c；diag_fault.c 增环形指令缓冲/TTBR 观测。回归全绿（单元 failures=0 / 差分 9/9 / 编码 53/53）。证据：build/boot-r7.log、build/diag-r7.log。下轮：用 dbg 包 System.map 定位 brk 所在函数与调用链，diag_fault 环形缓冲比对进入陷阱前指令路径，逐条修复。
- 2026-12-02 · **BUG() 陷阱根因闭环：CSEL 无条件选 Rn（commit `f00253c`）+ 指令补齐批次（commit `1a831b1`）**。定位链：dbg 包（tuna 下载 linux-image-6.1.0-50-arm64-dbg_6.1.176-1，普通 image 包的 System.map 只是占位）带符号 vmlinux → addr2line 判定 brk 落点=alloc_init_pud（mmu.c:329 `BUG_ON(pud_val(old_pud)!=0 && pud_val(old_pud)!=*pudp)`）→ diag_fault 监视链收敛到 `pgd_addr_end` 的 `csel x28,x28,x21,lo`：CSEL 实现无条件取 Rn、完全忽略 taken。内核 fixmap_remap_fdt（virt=0xFFFFFFFBFFDC0000,size=2MB,alloc=NULL）本应一轮退出，却因 cond=false 仍选 boundary 越入空 pgd 504 → p4d_none + BUG_ON(!pgtable_alloc) → brk #0x800。修复：`res = (taken ? rn : rm) & mask`；新增单测 csel taken=false 应选 Rm（此前差分/单测只覆盖 taken=true 全绿，教训：**条件选择类必须双向用例**）。注意：PTE 高位 0xe8<<48 是 6.1.176 内核自身的软件位（movk x2,#0xe8,lsl#48），非杂散值。随后按同法补齐：HVC（hyp-stub 契约，调用即返回）→ 解锁 finalise_el2；UMULL/SMULL → 解锁 sched_clock；BLR → 解锁 sched_clock blr x0；LDRSW → 解锁 cgroup_css；ID_AA64MMFR2_EL1(0xD5380740) → 解锁 kaslr_requires_kpti。每步 make check 全绿。**新卡点（下轮起点）**：已再前进一步——补齐 ADD/SUB 扩展寄存器形式（bit21=1，option/imm3；原被误当 imm12 立即数，致 vsprintf `pointer` 计算跳表 `add x6,x5,w6,sxth #2` 野跳转）后，最新现场（diag-r8n.log 重跑版）：err=3 数据访存故障，pc=0x40c8ead4（PA 区，MMU 关或 idmap），fault_addr=0xfdfdfdfe3f7b7df0（形似内核毒值/未初始化模式）。下轮：addr2line 定位 pc 符号 + 盯该访存的来源指针链。**已定位（r9 续）**：pc 符号=__pi_strlen（strlen.S:194 `ldp x2,x3,[x1]`），调用链=do_settimeofday64（timekeeping.c:1347，hctosys 设系统时间）→ clock_was_set（0xffff800008163c94）→ … → strlen(x0=0xfdfdfdfe3f7b7dfc 毒值)；调用点执行于 PA 形式 pc（cpu_replace_ttbr1 的 idmap 段，正常）。即内核已推进到**时间子系统 hctosys 阶段**（距横幅极近）；毒值指针疑为更早某次写坏的数据（0xfdfdfdfe3f7b7df0 形似未初始化/污染模式），下轮：① 在 clock_was_set 内部各 bl 前后 dump x0，定位 strlen 的直接调用者；② 排查 hctosys 读到的 RTC/时钟数据是否被模拟器某语义缺口写坏。**追加观测（diag-r9e.log）**：故障时 sctlrM=1、ttbr1=0x41652000（reserved_pg_dir，cpu_replace_ttbr1 idmap 段正常切换）；紧邻的 fdt_path_offset 调用参数 fdt=0x4236e000/path=0x417d8000 语义颠倒（path 疑被换成 fdt 地址）——do_settimeofday64 不可能调 fdt 解析，**指向 cpu_replace_ttbr1 前后某次分支/返回语义仍有缺口**，下轮从 clock_was_set 内部（0xffff800008163c94）逐 bl 跟踪 x0/x6 演变即可收敛。**决定性结论（diag-r9f.log）**：clock_was_set 的 VA 形式钩子（0xffff800008163ce4 等）全程未命中——即该函数以 **PA 形式 pc** 执行（PA=0x41663c94+，与 lr=0x4166715c 一致）。PA 形式执行非 idmap 代码时 adrp/adr 等 PC 相对寻址全部算错，正是毒值指针的来源。下轮首要任务：定位**执行流何时从 VA 形式 pc 滑入 PA 形式**（疑 cpu_replace_ttbr1 的 idmap 段返回 VA 的分支，或其前后的 bl/ret 缺口），方法：探针监测「pc 高位从 0xffff8000 变为 0x0000004x 的首次时刻」并 dump 前后 8 条指令与 lr。**检测器现状（diag-r9g.log）**：相邻指令比较版检测器未命中（尾部整段均 PA 形式：`bl 0x97d89e16`@0x41667158 → strlen@0x40c8e9b0，lr 链 0x4166715c→0x416671fc→0x416684cc），说明滑移非相邻指令间发生——可能经 take_exception/eret 或更早的例外窗口切换，下轮改用全局标志「曾见 VA 后首个 PA 即停」并 dump 例外进出（vbar_el1/elr_el1）。已确认无碍线索：idmap 段本身正常（ttbr1 切 reserved_pg_dir 是预期行为）。**决定性进展（diag-r9g/h 日志）**：全局标志版检测器仍未命中且 VA 形式钩子（p4d-ck/setpte/map-call）全程静默——即当前构建下**内核引导尾部整段以 PA 形式 pc 执行，从未切换回 VA**。对照 r8f（LDRSW/mmfr2 修复前）曾达 VA cgroup_css：回归窗口锁定在 mmfr2 修复后暴露的 `__primary_switch` KPTI 分支路径（kaslr_requires_kpti 返回值改变 head.S 的 VA 切换序列）。下轮：反汇编 head.S `__primary_switch`（PA 0x4166xxxx 段）MMU-on 后的 br-to-VA 序列，核对 x4/x23 的 VA 计算与 RELA 填充值；探针在 msr sctlr_el1（二次置 M=1）后 dump br 目标寄存器。**r9 最新卡点（下轮起点）**：ADD/SUB 扩展寄存器 + MADD/MSUB（op 位=bit15，vmlinux 实测）+ UMULH/SMULH �齐后，boot 推进至 vsprintf `put_dec_full8`（vsprintf.c:272）的 `ldrh w2,[x6,x2,lsl #1]` 数据故障（pc=0xffff800008cad518，fault_addr=0x54726820，x6=0xffff800008ef3200 数字表，x2=0x9c19b10 巨大下标）。put_dec_full8 约定入参 < 10^8，巨大下标说明上游 put_dec 的除 10^5 算链（UMULH 魔数除法，x11=0xabcc77118461cefd）传入的余数已被污染，或除法链本身语义仍有缺口。下轮：① 探针在 put_dec 入口 dump 被打印的 64 位值与其来源（哪个计数器/变量）；② 逐条核对 put_dec_helper4 的 UMULH 魔数除法与 msub 余数链（现 MADD/MSUB op 位=bit15、UMULL bit21=L、UMULH bits23-21=110 均已实测对齐）；③ 顺带确认故障时 UART 是否已有输出（out 仍为空则继续排查 earlycon 路径）。**补充（diag-r9k.log）**：put_dec 入口 x0=0xffff800009cb39a0（buf 合法）、x1（被打印值）=0xfffffbfffdd6e000 ≈ 2^64−1.1e12（差值 0x40000272000 内含 0x40000 PA 形态）——该值本身疑被上游污染（非正常待打印计数），q=n/10^8≈0x2AF31D1894 计算正确但余数超 put_dec_full8 契约（163M>10^8）。下轮优先追 x1 值的写入源头（哪个 printk 调用点、什么变量）。证据：build/boot-r9c.log、build/diag-r9j.log。**根因画像（r9 定量）**：尾部执行的 PA=0x4166715c 与内核自身页表映射的 PA=0x4016715c 相差 **+0x1500000**——Image 内嵌内核文本存在两份（引导入口 image offset 0x1668d90 落在第二份内），MMU 后 VA 线性映射指向第一份（PA 0x40xxxxxx）而 pc 在第二份（PA 0x4166xxxx）执行，双拷贝混用令相对寻址/绝对地址互相矛盾（毒值指针与 fdt 参数颠倒皆源于此）。下轮候选方案：① boot.c 装载/入場基址改为与内核页表假设一致（_text=PA 0x40000000 对应的第一份），或 ② 对齐双份拷贝（去重）；改后复跑 boot 验证 VA 执行恢复。旧线索存档：野跳转现场 x7 含 ASCII "ERROR"、x19 指向 rodata 字符串——内核曾进入报错/打印路径。补充现场线索（diag-r8o.log）：x5=0xffff800008cb2a3c（合法内核文本地址）与野 pc 仅高 16 位不同（0xffff8000→0x00026400，疑似 ADRP 类高位计算或加载污染）；x7=0x726f7272450a3201 含 ASCII "ERROR" 字符串、x19 指向 rodata 字符串（0xffff800009cb3bb7，奇地址）——野跳转发生在内核报错/打印路径附近。**重大线索**：x5 落在 vsprintf 的 `pointer`（%p 打印，vsprintf.c:2397）内——内核已进入 WARN/BUG 报错打印流程，推进深度远超预期；且 boot CLI 的 out 为空，**UART/earlycon 输出可能未被捕获**——下轮优先核实 earlycon 打印是否丢失（若丢失，内核报错信息一直未被看到，可据此直接读出真实卡点）。已核实：mkdtb.py 默认 bootargs 已含 `console=ttyAMA0 earlycon=pl011,mmio,0x09000000`，UART 捕获链路完好（machine.c uart_wr 写 DR 即回调 out_cb）——**out 为空说明野跳转发生在内核任何 UART DR 写入之前**，报错文本是在 sprintf 缓冲阶段被野跳转打断的，符合 vsprintf pointer 现场特征。证据：build/boot-r8b.log~boot-r8f.log、build/diag-r8b~r8m.log。
- 2026-12-02 · **野跳转根因闭环：ADD/SUB 扩展寄存器形式未实现（commit `7f4a104`）**。定位链：diag_fault 环形缓冲锁定野跳转前一条 pc=0xffff800008cb2a38 → 带符号 vmlinux capstone 反汇编=vsprintf `pointer()`（%p 处理）跳表分发 `br x6`：`adrp x6` + `ldrh w6,[x6,w5,uxtw#1]` + `adr x5,0x8cb2a3c` + **`add x6,x5,w6,sxth#2`（0x8B26A8A6）** → 探针实证 add 前后 x6 从 0xb9 变 0x2640008cb2a3c=0x5+(0x2E4<<32)，即旧实现把 bit21=1 的扩展寄存器形式当移位寄存器，option<<3|imm3(=42) 被误作移位量（0xb9<<42）。修复：ADD/SUB 寄存器块按 bit21 分流，实现 option(UXTB/UXTH/UXTW/UXTX/SXTB/SXTH/SXTW/SXTX)+imm3；双向单测（sxth 正向 +0x2e4 / 负向 -2<<2 符号扩展 / sub 扩展）。回归 make check 全绿（单元 failures=0 / 差分 9/9 / 编码 53/53）。**新卡点（下轮起点）**：err=3 访存故障，pc=PA 0x40c8ead4（VA 0xffff800008c8ead4 = `strlen`+0x124），故障指令 `ldp x2,x3,[x1]`，x0=x1=0xfdfdfdfe3f7b7df0/dfc（0xdf 填充模式=未初始化/被污染内存），x30=PA 0x4166715c（Image 偏移 0x1667158，stub/引导段代码，`mov x0,<常量串>` 后 bl 调入 strlen 链）；此时 ttbr1=0x41652000（非 r8 的 0x4200b000）。下轮建议：① 用探针盯 Image 偏移 0x1667158 调用点的 x0 来源（谁把字符串指针换成 0xdfdf 垃圾）——查该函数的调用链与缓冲区初始化；② 核对 stub 段 memcpy/str 类指令语义；③ 结合 System.map 解析 x30 链回溯。证据：build/diag-r9b.log、build/boot-r8*.log。
- 2026-12-01 · 当前卡点（下轮起点）：版本横幅仍未达。新收敛的根因：**内核 head.S 自建 init_pg_dir 的表内容损坏**——实测 init_pg_dir root[256]=0x4200B003（正常 TABLE 项，指向 root 自身应为 PUD 表）且 root[0]=0x4200B00300（=同一描述符 <<8 的错位写入，落在低 0x800 处），fixmap 窗口 PTE 因此为 0 → `__create_pgd_mapping_locked` 遍历失败。下轮建议：① 用 diag_fault 的 step-hook 盯 head.S `__create_page_tables` 的 `__create_table_entry` 写表循环（`str x16,[x4,x5]` 类寄存器偏移 STR），逐条比对写入地址/值——疑点集中在「寄存器偏移访存的 scale/extend 处理」或某条 STR 被多写一次（值 <<8、地址 -0x800 恰为字节错位形态）；② 修复后以 mmu_walk 全路径直通（legacy 回退应不再命中）复跑 boot 至横幅；③ 每改一处 make check + diag_fault 快速回归。证据：build/boot-walk.log（最新实测）、本轮 run 日志。

## 5. 下一步
**波7c 之后的 JIT 可靠性路线**（压力/长跑/boot 度量已收口，见 `docs/design/jit.md` §6）：
1. ✅ 波7d 已打通 MMU 路径（`jit_fetch_pa` + TB 键 + 延迟合并失效）：boot hits 420→912M、端到端 0.97×→1.07×（3e9）；恒等映射特例未单独做，走通用遍历；
2. SMC 失效由整体 `jit_flush()` 改为页粒度（按被写页清 TB + jump-slot），消除 4096 次
   维护风暴下 ≈0.03× 的退化；
3. 修 ERET 取当前 EL bank 的限制（异常入口按来源 EL 保存 ELR/SPSR，ERET 按 SPSR.M 选 bank），
   补 EL0→EL1h 双向单测；
4. JIT 增翻译期 per-insn hook（仅调试构建）以对齐解释器逐拍诊断。
**L4a 收口（承接波4b）**：busybox 完整 `/init` 脚本运行至末尾 L4 行，但中间 applet 仍有 SIGSEGV/SIGILL 长尾。
要点：
1. 用 `tools/diag_r50h.c`（EL0→EL1 跳变检测，注意 `take_sync_exception` 后 hook 首次见 pc=vbar+0x404）继续捕获未定义编码；
2. 新指令按「clang 编码对拍 + Unicorn(QEMU) 逐 lane oracle + 双向单测」入库，参考 D12/D14；
3. SIGSEGV 首现（`uname -m`）需用 `diag_r48`/`diag_r50h` 抓 elr/far/esr 定性（疑另一条 SIMD/访存缺口）；
4. 信号链已通（sigframe/sigreturn + fpsimd 恢复），可作 Frida/ptrace 前置；
5. 每轮 `make check` / `make diff`（不得回退 49/49）/ `make boottest` 回归并留档 `build/`。

## 6. 纪律（沿用）
三实现互为基准（C 被测 / Python refmodel / clang 编码对拍）；「理论上能跑」不算完成，必须有本机可复现实测；所有改动落在本目录内；环境受限项写明替代验证。

## 7. 波12 L4b 状态（2026-12-17）
- **根因闭环**：ACK `android14-6.1` 为 VA_BITS=39（实测 tcr T0SZ=T1SZ=25、4K granule），硬件翻译 3 级、首级 shift30；模拟器 `mmu_walk_core` 硬编码 48-bit/4 级（shift39），规范高地址恒取根索引 0x1FF → fixmap/early_memremap 全部遍历失败走 legacy 回落 → `fixmap_remap_fdt` NULL → setup_machine_fdt 死循环。证据：`build/w12-diag-mmu.log`（修复前）。
- **修复**：`core/arm64.c` 新增 `mmu_top_level()`，按 TCR.T0SZ/T1SZ 选择规范域与起点级别（≤39 三级 shift30；否则四级），块输出位宽取本级 shift；`armemu_dbg_walk_dump` 同步。双向单测 `tests/test_core.c::test_va_bits_walk` 11 项全 PASS（block/page、AF/PXN/UXN、偏移边界、无效项、域选择、48-bit 切换）。
- **推进**：ACK 通过 `fixmap_remap_fdt`，注册 earlycon pl11，串口输出至 `start_kernel` 深层（bootconfig/percpu/zone/SLUB/trace event verifier）。日志 `build/w12-boot-fix.log`。
- **下一阻塞**：pc=`0xffffffc008342778` = `__rmqueue_pcplist+0xef8`，`brk #0x5512`（Clang UBSan trap）。调用链 workqueue_init_early→idr_alloc→radix_tree_node_alloc→kmem_cache_alloc→new_slab→__alloc_pages→get_page_from_freelist→__rmqueue_pcplist；gfp=0x52018→migratetype=3(CMA)，fallbacks[3]={0,0,0}，free_area[10].free_list[0] 三次为空后落入 abort 块（nr_free=0x6c、fl[1] 非空）。页表翻译已核实正确；需带符号 vmlinux/DWARF 或上游源码逐块比对，候选缺口含 brk#imm 异常投递语义。证据 `build/w12-diag-fault7.log`。
- **回归**：make check 0（failures=0、asm 51/51、fpvec 842/842、enc 53/53、memguard 0）、boottest/android_check/stress 全 0；Debian 真核回归 rc=0 且 6 条 L4-REAL-USERLAND（含 /init running）。日志 `build/w12-make-check-final.log`、`build/w12-debian-regress.log`。
- **工具**：`tools/kallsyms_extract.py`（Image 内嵌 kallsyms→System.map，N=93914）、`tools/diag_l4b_mmu.c`（TCR/回退访问/寄存器/页表 dump 探针）。

## 8. 波14 L4b 状态（2026-12-17）
- **长静默定性**：非「仅慢」，是定时器中断风暴。`diag_l4b_time` PC 直方图常驻 `handle_fasteoi_irq/gic_handle_irq`，IAR/EOIR 计数数十万而 `irq_vec_enter` 极少（同一次进入内 do-while 反复取 IAR），pending bit36 恒置、INTCLR 仅 1 次。
- **修复**（core/machine.c / core/arm64.c / tools/mkdtb.py）：① SP804 t1 窗口 +0x100→+0x20（timer-sp.h TIMER_2_BASE）；② ARM generic timer 比较器到期拉高 PPI30/PPI27（电平语义）；③ CNTP/CNTV_CTL MRS 动态合成只读 ISTATUS(bit2)（旧实现恒 0 → 驱动不重编 CVAL → 永久风暴）；④ DT 时钟树统一 54MHz=CNTFRQ_EL0（原 24MHz 使 ns↔tick 换算出负 delta）；⑤ DAIF sysreg 按 PSTATE[9:6] 平移（原 I 位恒 0 → preempt_schedule_irq BUG）。另补 Android init 所需 AdvSIMD：跨向量 UADDLV/SADDLV/UMAXV/UMINV…、成对 SADDLP/UADDLP/SADALP/UADALP、浮点 FADDP/FMAX*/FMIN* across、ZIP/UZP/TRN、MOV/UMOV/SMOV 元素、UMULL/UMLAL/SMULL/SMLAL。
- **推进**：ACK 串口越过 console/ttyAMA0、`[0.38…]` 时间戳、scheduler tick/RCU、initramfs 解压、`Freeing unused kernel memory`、`Run /init as init process`、`random: crng init done`、**`init: init first stage started!`**；随后 EL0 数据访存 MEM_FAULT（err=3，pc=EL0 VA，待取证）。日志 `build/w14-mul.log`/`w14-fault.log`。
- **追加修复（回归中发现）**：IRQ/FIQ 注入向量恒取 VBAR+0x280/+0x200，EL0 来中断应走 +0x480/+0x400；Debian 因此在本应进入用户态时于 `__hrtimer_run_queues+0x28` err=3。按来源 EL 选择向量后恢复。双向单测 `test_irq_vector_lower_el_w14`。
- **回归**：`make check`/`make boottest`/`make android_check`/stress RC=0（最终复跑见 `build/w15-*`）；Debian 真核 `err=0`、5 条 L4-REAL-USERLAND（`build/w14-debian-vecfix.log`；对照修复前带比较器时 err=3）。单元 failures=0（新增 PPI/SP804-t1/DAIF/SIMD across/向量选择双向单测）。
- **工具**：`tools/diag_l4b_time.c`（PC 环形采样+符号化直方图+里程碑快照+MMIO/异常/信号取证）；`tests/test_core.c::test_arch_timer_ppi_w14 / test_sp804_t1_layout_w14 / test_simd_across_w14`。
- **下一阻塞**：Android init 用户态 EL0 数据访问 MEM_FAULT；继续用同一探针的 EL0 同步异常/ fault_addr 取证闭环。

## 9. 波15 L4b 状态（2026-12-17）

- **定性**：波14 的 EL0 MEM_FAULT 根因是 **`dc zva` 吞掉已注入的数据中止**。现场 `pc=0x4a9d04`
  （init `.text`，非 PIE EXEC）、指令 `d50b7423`=`dc zva, x3`、目的 VA=`0x0200007e26fff040`、
  FAR=`0x…fff000`、ESR=`0x92000045`(EC=0x24/FSC=0x05/WnR=1)。memset 跨入未映射用户页时
  `mem_write` 正确注入 abort（EL→1、pc=VBAR+0x400），但 DC ZVA 分支仍执行 `e->pc=next;return 0`，
  异常被吞：CPU 停在 EL1 顺序跑用户循环（`[el-changes][255] pc=4a9d08 el=0→1 exc=1`），
  同指令在 EL1 重放翻译失败落 legacy 回落 → PA=VA 越界 → err=3。
- **修复**：`core/arm64.c` DC ZVA 检测 `e->exc_injected` 时 `return -1`（不推进 pc）；
  双向单测强化 `test_dc_zva_memwrite`（pc=VBAR+0x400、FAR/ESR、向量续跑 exit）。
- **顺带修复**：① 缺失标量 FP 转换 FCVTPS/FCVTPU/FCVTMS/FCVTMU/FCVTAS/FCVTAU
  （init 首个 SIGILL 源 `pc=0x367634 insn=0x9e29000a`=`fcvtpu x10,s0`；新增 `fp_fcvtr`，
  编码 clang 对拍，单测 12 项）；② `id_aa64pfr1_el1` 注册编码误用 CRm=5，改正为
  `0xD5380420`（S3_0_C0_C4_1；旧码经兜底同样读 0，无行为差异）。
- **推进**：修复后 700M/800M 预算无 MEM_FAULT（`err=0`，日志 `build/w15-probe-after.log`），
  串口越过 `init: init first stage started!`，新到达 `init: InitFatalReboot: signal 11`
  与 `Kernel panic … Attempted to kill init! exitcode=0x0000000b`（`build/w15-fault-serial.txt`）。
  尚未到挂载 /system / property / 早期 service。
- **下一阻塞**：SIGSEGV（EL0 数据中止 `far=0x10 fsc=5 wnr=1 elr=0x4a9c9c`；该处
  `stur q0,[x4,#-0x10]` 且 `x4=x0+x2=0x20` → 写 VA 0x10）。疑为上游 tagged 指针/长度污染，
  需继续取证（进入该 memset 前 x0/x2 写入者、tagged pointer 全局 0x51304f 来源）。
  证据 `build/w15-abortring.err`、`build/w15-disasm-init-zva.txt`。
- **回归**：`make check`/`diff`/`boottest`/`android_check`/stress 全 RC=0（日志 `build/w15r-*.log`，汇总 `build/w15r-summary.txt`）；Debian 真核 `--max 2e9` `err=0`、4 条 `L4-REAL-USERLAND`（含 `/init is running on arm-emu`，`build/w15-debian-regress.log`）；单元 `failures=0`（`build/w15-test-core.log`）。
- **工具**：`tools/diag_w15_fault.c`（EL0 fault 取证探针）。

## 10. 波16 L4b 状态（2026-12-17）

- **定性（实证闭环）**：SIGSEGV 根因是 **`take_exception()`（IRQ/FIQ）ELR/SPSR 银行错误**。
  EL0 来中断时旧码写 `elr_el[0]/spsr_el[0]`（架构无 ELR_EL0），内核在 EL1 执行 `eret`
  读 `elr_el[1]/spsr_el[1]`，拿到上一次同步异常残留的陈旧 ELR。实测：cyc=415,938,127
  用户态 IRQ（VBAR+0x48c）→ cyc=415,952,799 `eret` 目标=陈旧 `0x4a9cc8`
  （init!memset 中段；跳过 `x3=x0&~0xf`，残留 0x10）→ `stp [x3,#0x20]=0x20`
  数据中止（far=0x20）→ SIGSEGV。**排除** TBI/tagged pointer、页表遍历、权限、长度污染
  （fatal memset 实参 x0=0x020007de6ff5540/x2=0x40 正常，add 结果正确）。
  证据：`build/w16-fatal.err`（`[usteps]`/`[chg-*@fatal]`）、`build/w16-reboot.err`。
- **修复**：`core/arm64.c::take_exception` 写 `e->elr_el[1]/e->spsr_el[1]=[目标 EL1 现场]`；
  双向单测 `tests/test_core.c::test_irq_eret_bank_w16`（IRQ+FIQ 共 8 项）；
  负向对照（旧实现编译同测）8 项全 FAIL（`build/w16-neg.log`）。
- **顺带修复两个真实 SIMD 缺口**：①逻辑 3-same 只实现 AND/BIC，缺 ORR/EOR/ORN，
  且旧掩码忽略 bit29(U) 会把 EOR 误判为 AND——统一为 U/opc 精确译码
  （编码基准 `tests/simd_logical_w16.S`，含 init 实测指令 0x4EB01C42=`orr v2.16b,...`）；
  ②ADDP 标量形式 `addp Dd,Vn.2d`（0x5EF1B800）未实现——新增分支。单测
  `test_simd_logical_w16` 7 项。证据 `build/w16-undef*.err`、`build/w16-abort4.err`。
- **推进**：官方三件套 `--max 4.8e8` rc=1 err=0，串口越过 `init first stage started` 与
  `Freeing unused kernel memory`，加载 virtio_blk/virtio_console/virtio_dma_buf/virtio_mmio
  内核模块；随后 `reboot: Restarting system with command 'bootloader'` /
  `Reboot failed -- System halted`。日志 `build/w16-android-boot.json`、
  `build/w16-android-serial.txt`。未达 /system 挂载 / property / zygote。
- **下一阻塞（环境缺口，非模拟器缺陷）**：信号号实测 signum=6=SIGABRT，来自
  `FirstStageMain` 的 LOG(FATAL)：**`"Failed to mount required partitions early ..."`**
  （`build/w16-abort4.err` 捕获 `InitAborter` 的 msg_ptr 并读出文本；fp 回溯
  `FirstStageMain(0x30a89c)→LogMessage::~LogMessage→SetAborter lambda→InitAborter→abort`），
  随后 InitFatalReboot → `reboot(...,RESTART2,"bootloader")`。根因：DTB 声明
  virtio-blk@0xa000200/virtio-console@0xa000400，机器模型仅实现 net@0xa000000；
  generic ramdisk 无 fstab//system/bin/init。下一波建议实现 virtio-blk MMIO 槽，
  或构建含 fstab 的可挂载 initramfs/system 方案。
- **回归**：make cli/check/diff/boottest/android_check/stress 全 RC=0（单元 failures=0，
  含 test_irq_eret_bank_w16 8 项 + test_simd_logical_w16 7 项；asm 51/51、fpvec 842/842、
  memguard/fdt PASS；`build/w16r-*.log`）；Debian 真核 `boot_run.py --jit 0 --max 2e9`
  rc=1 err=0、cycles=1,999,999,790、serial_sha256 与修复前一致、5 条 `L4-REAL-USERLAND`
  （`build/w16-debian-regress.log`）。
- **工具**：`tools/diag_w16_init.c`（每步快照 + 寄存器变化链 + memset 实参环 +
  异常边界窗口）；`tools/diag_w16_reboot.c`（SVC/UART 周期 + 重启信号溯源）。

## 11. 波18 L4b 状态（2026-12-18）

- **根因闭环**：EL1 访问低半用户 VA 时 `mmu_walk_core()` 遍历失败即走
  `mmu_boot_translate()` 恒等回落（VA 当 PA），低半地址超出 memsz → fatal
  `err=3`（`__arch_clear_user+0x10`，fault=`0x5555_7f60d8`，cyc=469,526,259；
  `build/w18-diag.err`）。模拟器此前仅支持 EL0 数据中止注入。
- **修复**（core/arm64.c）：新增 `mmu_walk_full()`——按 TxSZ 规范判定 TTBR0/TTBR1、
  TBI0/TBI1 忽略顶字节 VA[63:56] 并以 bit55 符号化、EPD0/EPD1→翻译错误 L0、逐故障级号；
  mem_read/write 低半/非规范/EPD/EL0 一律注入（EC 随来源 EL：0x24/0x25），
  仅 EL1+ 高半保留线性映射回落；AP[1]/AP[2] 权限检查；同步异常向量按来源 EL 选
  +0x400/+0x200（上次 EC=0x25 失败正是恒用 +0x400 落入 el0_sync 无分支）。
- **TBI 二次修正**：首轮只忽略 bit55，带 MTE tag（顶字节 0x02）的 init 指针
  `0x0200_07de_6ff62800` 被判非规范 → `str x8,[x28,#0x1F00]` 无限同一中止
  （esr=0x92000044、elr=0x4af41c，`build/w18-time.err`）；改为忽略整个顶字节后推进。
- **推进**：init 越过 clear_user → first stage started → virtio 模块加载 → `/system`
  ext4 挂载成功（`build/w18-android-full2.log`）；运行 `rc=1 err=0 cycles≈9e8`。
- **新阻塞**：真实 SIMD 缺口链——`bif`(0x6EE71CA3) 与单结构 `ld1 {v0.s}[0]`
  (0x0D408120) 本波已补齐（Unicorn/编码基准对拍语义，新增两个单测），当前停在
  `ushll v1.8h,v1.8b,#0`(0x2F08A421) @0x7ff7ef720c → SIGILL kill-init
  （`build/w18-diag-sigill4.err`、`build/w18-android-full4.log`）。属性/service/zygote 未达。
- **回归**：`make check`/`make diff`/`make boottest`/stress RC=0（test_core failures=0、
  fpvec 842/842、enc 53/53、memguard=0）；Debian 真核 `--jit 0 --max 2e9`
  rc=1 err=0、cycles=1,999,999,790，去时间戳后串口与 `build/w17-debian-stock.log`
  逐行一致（同为 kill-init panic；raw sha 差异仅来自时间戳数值），见
  `build/w18-debian-regress.log`。
- **风险/未建模**：PSTATE.PAN、表描述符 APTable/XNTable/PXNTable 继承、AF、
  取指 XN/PXN；高半 EL1+ 仍保留 legacy 回落；单结构 LD1/ST1 后变址形式未覆盖。
- **工具**：`tools/diag_w17_fault.c` 增故障 MMU 现场 dump；诊断日志
  `build/w18-diag*.err`、引导链 `build/w18-android-full{,2,3,4}.log`。

## 12. 波19 L4b 状态（2026-12-18）

- **推进式补齐 3 族 ISA 缺口**（全部经 Unicorn(QEMU) 金标准 + clang18 编码基准 +
  双向单测）：①`USHLL/USHLL2/SSHLL/SSHLL2`（long shift left，init 实测停点
  `ushll v1.8h,v1.8b,#0`=0x2F08A421）；②`LD1R/LD2R/LD3R/LD4R`（load and replicate，
  停点 `ld1r {v3.4s},[x9],#4`=0x4DDFC923）；③`MLA/MLS`（vector，停点
  `mla v2.4s,v3.4s,v5.4s`=0x4EA59462）。实现位于 `core/arm64.c` wave7a 共享语义层
  （解释器+JIT 同语义），参考模型 `tools/simd_ref.py` 同步。
- **init 新位置（实测串口行）**：`/system/bin/init` 已进入动态链接阶段，linker 报
  `CANNOT LINK EXECUTABLE "/system/bin/init": cannot locate symbol
  "_ZN7android4base17G?ExecutablePathEv"` → init `exit_group` → panic
  `exitcode=0x00000100`（`build/w19-android-full3.log`）。全程 **`[undef]` 计数 0、
  无 SIGILL**；运行 `rc=1 err=0 cycles=899,999,528`（预算耗尽，非模拟器 fatal）。
- **第一个非指令类阻塞**：用户态动态链接符号解析失败——linker 报
  `cannot locate symbol "_ZN7android4base17G?ExecutablePathEv"`（打印名含异常字节）。
  磁盘镜像核验：init `.dynstr` 符号串完整、`DT_NEEDED` 首项 `libbase.so`，且 libbase
  `.dynsym` 导出该符号（GLOBAL FUNC），故非「缺库」；但打印名污染提示模拟器用户态
  访存/执行仍可能有未覆盖瑕疵或 linker 版本策略问题。全程 `[undef]`=0，非新增译码
  缺口；本波不强行实现 linker/服务/IPC，标记待下波专项定位。
- **未实现（实证排除）**：`SQSHLL/SQSHLL2` 在 AArch64 不存在（左移加宽不会溢出，
  饱和无意义；ARM ARM 页 404、capstone/clang 均无该指令），不伪装覆盖。
- **用例数**：fpvec 新增 99（36 long-shift + 51 LD*R + 12 MLA/MLS），
  `make diff` 941/941；test_core 新增 25 断言（longshl 13 / LD*R 7 / MLA 5），
  failures=0。
- **回归**：`make check`/`make diff`/`make boottest`/`make android_check`/stress
  RC=0（详见 `docs/android/L4B-STATUS.md` §16.5）；Debian 真核 `--jit 0 --max 2e9`
  见 `build/w19-debian-regress.log`（去时间戳串口与基线逐行一致）。
- **风险/未建模**：承波18 各项；LD*R 仅 load 族；USHLL 的 Rn==Rd 专门用例未做。

## 13. 波20 L4b 状态（2026-12-18）

- **根因闭环（符号解析失败）【实测】**：`mem_read/mem_write` 只按访问基址翻译一次，
  随后线性读写 `e->mem[addr+i]`；AArch64 非对齐访问跨 4K 页边界时硬件会逐页拆分，
  模拟器未拆。文件映射的相邻虚拟页对应物理不连续的 page cache 页，于是 linker 读
  init `.dynstr` 的 `_ZN7android4base17G…`（`G` 在页尾 0xfff）时把下一虚拟页的
  `et` 读成物理邻页首两字节 `e0 03`，符号名污染 → `cannot locate symbol` →
  init `exit_group` → panic `exitcode=0x100`（原停点见 `build/w19-android-full3.log`）。
- **字节证据**：干净副本 PA=`0x601E3FED`（与文件 0x6fed 逐字节一致）；污染页
  PA=`0x60201000`（内容与文件页 0x6000 一致、仅跨页部分被邻页污染）；第一读坏偏移
  = 符号内 +19/+20；写入者 = EL0 8B load PC=`0x7ff7fa49d4`（VA=`0x5555556ffa`），
  另两条同族 PC=`0x7ff7fa4784`/`0x7ff7fa49d0`（`build/w20-diag1.err`/`w20-diag11.err`）。
- **修复**：`core/arm64.c` mem_read/mem_write 顶部跨页逐段递归（MMU 开启且
  `(va&0xfff)+bytes>0x1000`），覆盖解释器/JIT/NEON/原子/DC ZVA；单测
  `test_cross_page_mem_w20`（读/写按页落盘、邻页哨兵、第二页缺页 FAR/注入）。
- **linker 通过**：重跑 GSI 无 `CANNOT LINK`/`cannot locate`，串口推进到 libc
  SIGILL；继续推进式补齐 3 个 ISA 缺口——LD1/ST1 多结构 size 门（`.2d/.1d`）、
  SHL 立即数、INS/MOV(element)（均含 clang/capstone 编码基准+双向单测）。
- **新阻塞**：`pmull v16.8h,v16.8b,v3.8b`=0x0E23E210 @0x7febf53cec（加密指令簇，
  推断 libcrypto/AVB 路径），property 初始化/init 第二段/zygote 未达。
- **回归**：`make check` RC=0（test_core failures=0、fpvec 941/941）、
  `make boottest`/`make android_check`/stress RC=0；Debian 真核 `--jit 0 --max 2e9`
  见 `build/w20-debian-regress.log`（去时间戳串口与基线比对）。
- **工具**：`tools/diag_w20_sym.c`（停机扫描/跨页直方图/代码窗 dump）；
  日志 `build/w20-android-full{,2,3,4}.log`、`build/w20-diag*.err`。
- **风险**：PMULL/PMULL2/AES/SHA 未实现；跨页 store 的部分副作用顺序未做双向用例；
  INS(element) 仅 Q=1；SLI/SSHR/SRSHR/UMOV/SMOV 未实现；承波19 权限细化未建模。

## 14. 波21 L4b 状态（2026-12-18）

- **PMULL 两族语义纠正**：A 族 `.8H<-.8B`（size=00，mask `0xFFE0FC00` 值
  `0x0E20E000/0x4E20E000`）是**逐字节 GF(2) 多项式乘**（等价 VMULL.P8）；
  B 族 `.1Q<-.1D`（size=11，值 `0x0EE0E000/0x4EE0E000`）才是 64×64 长乘。
  原实现把 A 族当 B 族；编码基准 GNU as + capstone，语义基准 qemu-aarch64-static
  8.2.2（33/33，`build/w21-pmull-qemu.txt`）。
- **MOVI/USHR 译码冲突修复**：MOVI 门缺 `bits23:22==0` 约束，误吞
  `ushr v0.2d,v1.2d,#63`=0x6F410420 等立即数移位；neon_decode 与解释器 DISP_27
  两处同补。修复前 BoringSSL AES-GCM KAT 密文 32B 正确、仅 tag 16B 错
  （pre-kernel write 抓取，`build/w21-android5-diag.err`）；单指令对拍 6/6 一致。
- **新增**：PMULL/PMULL2 A/B 四形式；单测 `test_simd_pmull_w21`（7 断言）、
  `test_simd_shift_imm_w21`（4 断言）；随机差分 `tools/crypto_diff.py`
  800/800（refmodel+Unicorn 双核对）。
- **推进**：KAT 通过，init 到 libfs_mgr/SELinux；因镜像缺 default fstab、
  vendor sepolicy/plat_sepolicy_vers.txt、apex SEPolicy.zip，按设计
  `reboot('bootloader')`——非指令类阻塞（详见 L4B-STATUS §18.4）。
- **回归**：`make check` RC=0（fpvec 941/941，`build/w21-regress2.log`）、
  `make boottest` RC=0、`make android_check` RC=0、stress 4/4 PASS；Debian 真核
  `--jit 0 --max 2e9`：cycles=1,999,999,790，去时间戳串口与基线
  `build/w17-debian-stock.log` 逐行一致（239/239，归一化 sha 相同），
  比对 `build/w21-debian-compare.txt`。
- **工具/日志**：`core/arm64.c`、`tests/test_core.c`、`tools/crypto_diff.py`、
  `tools/simd_ref.py`；`build/w21-android-full{4,5,6}.log`、
  `build/w21-android5-diag.err`、`build/w21-pmull-qemu.txt`、
  `build/w21-crypto-diff.log`、`build/w21-regress.log`。
- **风险/未建模**：AESE/AESD/AESMC/AESIMC、SHA1*/SHA256* 未实现（本机
  id_aa64isar0=0 未触发 hw 路径）；SLI/SRI 未实现；ghash 多块/4x 路径未单独对拍。

## 15. 波23 L4b 状态（2026-12-18）

- **根因（实证）**：AVC `denied { read } name="null" dev="tmpfs"
  scontext=u:r:kernel:s0 tcontext=u:object_r:tmpfs:s0` 由三要素构成——
  ① ACK android14-6.1 `CONFIG_DEVTMPFS=n`，GSI ramdisk `/init` fallback
  `mount("tmpfs","/dev",...)` + `mknod("/dev/null",S_IFCHR|0666,makedev(1,3))`
  （二进制字符串实测）；② plat_sepolicy.cil L69-70 fsuse trans 将 tmpfs inode
  标成 `tmpfs:s0`（`plat_file_contexts` L397 的 `null_device` 仅 restorecon 生效）；
  ③ plat 对 kernel→tmpfs chr_file 只有 write/getattr/relabel（L13127/L23423），无
  read/open/ioctl。`scontext=u:r:kernel:s0` 为第一阶段 init 正常上下文（system init
  ELF 含 setexeccon/u:r:init:s0，后续切换）。
- **修复**：`tools/android/make_vendor_img.py::VENDOR_CIL` 增
  `(allow kernel tmpfs (chr_file/blk_file/lnk_file/file/dir ...))`；重建
  `build/android/vendor.img`（sha256 `7b0aa199…19cac6`）；未改 GSI system.img、
  **未使用 permissive**（精确 allow，非规避）。
- **推进**：AVC 消失，`audit 1404 enforcing=1` 后无 denied；但 0.08s 后
  **SIGILL exitcode=0x4** panic（`build/w23-android-full.log` L265-266；cycles
  1.2e10，wall 5237.97s，serial sha da1c86bc…70e4a）。位置＝SELinux 策略加载完成
  并进入 enforcing 后的 init 早期用户态（第一→第二阶段窗口）；property/service/
  zygote 未达。
- **新阻塞取证**：`build/w23-sigill{4,5}.err`——panic 点 ELR=0x7ff2b87280、
  ESR=0x2a16c00、FAR=0x7ff7fd7bf4；pre-el0 环末段 `0x7ff7ef9e14→0x7ff7ff0878→
  0x7ff2b87280`；探针（`tools/diag_w23_sigill.c`，UART panic 触发即停，cyc≈1.976e9）
  **全程未捕获模拟器 EL0 undef 注入**，且 panic 时用户页表对 ELR/FAR 的 L2 项为 0
  （mm 疑已切换），指令编码未能取到——下波需在内核信号路径（do_group_exit/get_signal
  断点读 signr + 故障前用户态 backtrace）或绕过 printk ratelimit 的早期 UART 取证。
- **回归（补齐波22 欠账）**：`make check` RC=0（test_core/test_virtio failures=0、
  asm 51/51、fpvec **941/941**、enc 53/53、memguard=0、SELFTEST/ANDROID BOOTIMG
  PASS）、`make diff` RC=0（同上计数无回退）、`make boottest` RC=0、
  `make android_check` RC=0、stress 4/4 PASS；Debian 真核 `--jit 0 --max 2e9`
  rc=1 err=0、cycles=1,999,999,790、5 条 L4-REAL-USERLAND、去时间戳串口与基线
  `build/w17-debian-stock.log` 逐行一致（239/239，`build/w23-debian-compare.txt`）。
- **工具/文件**：`tools/android/make_vendor_img.py`、`tools/diag_w23_sigill.c`、
  `build/android/vendor.img`、`build/w23-android-full.log`、`build/w23-sigill{4,5}.err`、
  `build/w23-{make-check,boottest,android-check,stress}.log`、
  `build/w23-debian-{regress.log,compare.txt}`。
- **风险/欠账**：kernel 域对 tmpfs 权限放宽仅限模拟器环境（真实设备有 devtmpfs+
  ueventd restorecon）；/dev 节点仍无 null_device 标签，后续程序可能再暴露同类缺口；
  SIGILL 未定位到指令级根因（不虚构）。详见 L4B-STATUS §20。

## 16. 波24 L4b 状态（2026-12-18）

- **SIGILL 根因（第一现场实证）**：缺 AdvSIMD `UMIN`（vector）。修正探针两盲点
  （用户地址上界误写 `0x8000_0000`；undef 注入后 core 不回调 step_hook）后，
  在注入第一现场取到 `ELR=0x7ff2b87280 ESR=0x2a16c00 cur_insn=0x2ea16c00`，
  PA `0x7c2c7280` 字节 `00 6ca12e` = `umin v0.2s,v0.2s,v1.2s`
  （`build/w24-sigill.err`）。§20.4 的"未捕获 undef"系探针缺陷；panic 时按
  已切换的 TTBR0 遍历才得 0，非取指故障。
- **修复**：`core/arm64.c` 新增 SMIN/UMAX/SMAX/UMIN（mask `0x9F20FC00`，
  base `0x0E206400/0x0E206C00`）；双向单测 + Unicorn 差分 **288/288**。
  修后 init 进入第二阶段并到 property 初始化；随后在 init 自身
  `0x10bf64` 遇 `mvn v0.16b`=`0x6E205800` 再 SIGILL，遂补 MVN/NOT +
  XTN/XTN2（Unicorn **160/160**）。`core` 同时补 undef 注入后的 step_hook 回调。
- **推进**：修 MVN/XTN 后 **5e9 cycles 无 undef/panic**
  （`build/w24-sigill4.err`: `cycles=4996712048 nev=0`）；串口实测
  `init second stage started!`、`ro.build.fingerprint` property、
  vendor_init/ueventd/apexd 启动（`build/w24-android-run.log` L266/L275/L280/L282）。
- **新阻塞（非 SIGILL，未定位）**：ueventd(pid55) 在内核 `__do_kernel_fault`
  （pc `0xffffffc008042bb8`）对非规范 VA `0xfffead242fcb8bbf` 反复
  "Ignoring spurious kernel translation fault" 活锁（guest 39.34s 停住）；
  并行 AVC：`denied { search } name="/" dev="vdb" tcontext=unlabeled`
  （vendor 根未打 file_contexts 标签）。下一实验见 §21.4。
- **回归**：`make check` RC=0（asm 51/51、fpvec 941/941、enc 53/53）、
  `make boottest`/`make android_check`/stress 全 RC=0；Debian 真核
  `--jit 0 --max 2e9` rc=1 err=0、归一化串口与基线逐行一致
  （`build/w24-debian-{run.log,compare.txt}`）。
- **工具/文件**：`tools/diag_w24_sigill.c`、`build/w24-sigill{,2,4}.err`、
  `build/w24-android-run.log`、`build/w24-init-gap-scan.txt`（init.text 未实现
  编码静态清单：fcsel/uaddw/cmhi/cmtst/uqsub/ucvtf/neg/ld4/fmax/ldadd 等）。
- **风险/欠账**：MVN/XTN 为顺路修复；vdb 根 SELinux 标签缺失继续阻断早期服务；
  spurious-fault 活锁未定性到指令级（不虚构）。详见 L4B-STATUS §21。

## 17. 波25 L4b 状态（2026-12-19）

- **活锁定性（第一现场 + 源码对拍）**：FAR `0xfffead242fcb8bbf`（VA_BITS=39 非规范），
  故障点 `kmem_cache_alloc_bulk+0xcc`（`ldr x10,[x10]`，`ELR=0xffffffc00835e498`，
  `ESR=0x96000004` EC=0x25/FSC=0x04；`build/w25-fault.err` L17-L19）。指令语义：
  `x10 = sign_extend_56(cpu_slab->freelist) + s->offset(0x80)`，freelist 值
  `x9=0xdcfead242fcb8b3f`——**内核 SLUB 元数据污染，不是 uevent 载荷地址**。
  调用链 `mas_alloc_nodes←mas_preallocate←__vma_adjust←__split_vma←mmap_region←mmap`
  （修后 Oops trace，`build/w25-android-run.log` L313 起）。
- **重放机制（根因）**：模拟器把 `AT` 当 nop、`PAR_EL1` 未注册恒读 0；Linux v6.1
  `is_spurious_el1_translation_fault()` 的 `!(par & SYS_PAR_EL1_F)` 恒真 → 判伪故障
  → `__do_kernel_fault()` WARN 后 `return` → ERET 重放同 PC（w24 串口同 FAR 10 次）。
- **修复**：`core/arm64.c` 注册 `PAR_EL1`（0xD5387400）、新增 `at_stage1()`
  （AT stage1 变体；成功写 PA、失败写 `F|FST<<1`，非规范/EPD/缺根 DFSC=0x04）；
  `core/arm64.h` 加 `emu64_par_el1()`。单测 `test_w25_at_par_spurious` 15 项
  （映射命中/未映射/非规范/EPD/内核谓词/重复 fault 注入）。
- **推进**：修后活锁消失，内核走真实 Oops（`Unable to handle kernel paging request`/
  `Internal error: Oops`），但 `panic_on_oops=1` → `Kernel panic` 停机（L333）。
  用 vendor_boot DTB `/chosen/bootargs` 追加 `oops=warn`（未改 system.img）重跑：
  系统推进到 42.8s——`ueventd started`/解析 ueventd.rc、`apexd ActivateFlattenedApex`
  /Bind mount APEX，随后 init 在 EL0 遇未实现指令（undef→SIGILL，exitcode=0x4）→
  `Kernel panic - not syncing: Attempted to kill init!`（`build/w25-oowarn.log`
  L284-L319）。修复版探针第一现场（`build/w25-sigill.err` #1）：
  `ELR=0x7ff20a87fc ESR=0x260bc28 insn=0x1e60bc28`＝**`fcsel d8,d1,d0,lt`**
  （§21.5 已知缺口族）→ 新阻塞＝init 早期 EL0 `FCSEL`（波26）；该轮 SLUB 污染
  未复现（疑 RNG/分配历史非确定），污染写入者仍待抓。vdb 根未打 SELinux 标签仍在。
- **回归**：make check RC=0（asm 51/51、fpvec 941/941、enc 53/53）、boottest/
  android_check/stress RC=0；Debian `--jit 0 --max 2e9` rc=1 err=0、raw sha 与基线相同
  且归一化串口逐行一致（`build/w25-debian-run2.log`/`compare2.txt`）。
- **工具/文件**：`tools/diag_w25_fault.c`、`build/w25-fault.err`、
  `build/w25-android-run.log`、`build/w25-watch*.err`、
  `build/android/vendor_boot-w25-{nooops,oowarn}.img`、
  `build/w25-{make-check-final,boottest2,android-check2,stress2}.log`。
- **风险/欠账**：SLUB 污染根因未定位（不虚构）；`diag_w25_fault` 首次命中即退出；
  AT 仅覆盖 stage1 常见变体；Debian 基线为 JIT 关。详见 L4B-STATUS §22。

## 18. 波26 L4b 状态（2026-12-19）

- **ISA 缺口清单推进**：实现 `FCSEL`（0x1E200C00/0x1E600C00，cond=bits[15:12]
  经 NZCV 判定）、`UCVTF`（标量 FP-lane→FP，0x7E21D800 族）、`FMAX/FMIN`
  （0x1E204800/0x1E205800；NaN 传播 + 零符号规则经 Unicorn 拟合）、
  `UADDW/UADDW2`（目的占满 128 位、Q 只选 Vm 半区——实测纠正过）、`CMHI`、
  `UQSUB`（下溢置 FPSR.QC bit27）、`CMTST`、`NEG(vector)`、
  `LD2/LD3/LD4/ST2/ST3/ST4`（lane 交错多结构，无后变址形式）、
  `LDADD/LDADDA/LDADDL/LDADDAL`（LSE opc=0；Unicorn 不支持 LSE，见风险）。
- **对拍/单测**：每项写入 `tools/simd_ref.py` 独立 refmodel；`fpvec_diff.py`
  新增 375 例，解释器+JIT 双跑对 Unicorn **1316/1316**（TCG=1316 fallback=0）；
  difftest **52/52 asm + 1316/1316 fpvec**；`tests/test_core.c::test_w26_isa_gaps`
  覆盖正/反向（含 size=.1d 未分配）；新增 `tools/programs/w26_ldadd.asm`。
- **vdb AVC 修复**：根因＝自建 vendor.img 未预置 SELinux xattr，init 路径不
  递归 restorecon（vendor_file_contexts 虽在第二阶段加载成功，inode 仍
  unlabeled）。修复＝mke2fs 后用 `debugfs -w ea_set` 烧 `<2>`→vendor_file、
  `/etc*`→vendor_configs_file、策略文件→sepolicy_file、
  `vendor_file_contexts`→file_contexts_file，并附 `/vendor/etc/selinux/
  vendor_file_contexts`；写后 e2fsck 干净。w26b/w26c 实测 unlabeled AVC 归零。
- **推进（w26c，--max 3.2e9）**：rc=1 cycles=3,199,968,888 err=0；init 存活，
  第二阶段/secilc/apexd-bootstrap exit 0/linkerconfig（失败非致命）/
  prng_seeder/servicemanager 依次出现；47.36s `boringssl_self_test64` 干净
  退出非零 → init rc `reboot_on_failure reboot,boringssl-self-check-failed`
  → `Reboot failed -- System halted`（L330）。无 SIGILL/undef/crash_dump。
- **下一阻塞**：① boringssl 自检具体子项（AES/GCM、RSA/ECDSA KAT 或 DRBG）
  未捕获，标 skip；② linkerconfig `SANITIZER_DEFAULT_VENDOR is not defined`
  （vendor 资产缺口）；③ `/dev` tmpfs vda/vdb 节点 relabelto 被拒（plat 策略）。
- **回归**：make check RC=0（test_core failures=0、asm 52/52、fpvec 1316/1316、
  enc 53/53、memguard=0、ANDROID BOOTIMG PASS）、boottest/android_check/stress
  RC=0；Debian `--jit 0 --max 2e9` rc=1 err=0、cycles=1,999,999,790、归一化
  串口 identical（239/239）。
- **工具/文件**：`build/w26-android-run.log`/`w26b-android-run.log`/
  `w26c-android-run.log`、`build/w26-{testcore,fpvec,difftest,make-check,
  boottest,android-check,stress}.log`、`build/w26-debian-*`、
  `build/w26-ldadd-unicorn.err`、`build/android/vendor.img`（sha256 见脚本输出）。
- **风险/欠账**：Unicorn 2.1.4 对 LSE 原子抛异常/静默无效，LDADD 仅由
  refmodel+clang 编码基准+单测支撑；FMAX/FMIN 仅默认 FPCR 对拍；
  扫描剩余族（SADDW/SUBW/SQ*/AES/SHA 向量等）未做；SLUB 污染与 oops=warn
  沿用波25 欠账。详见 L4B-STATUS §23。

## 19. 波27 L4b 状态（2026-12-19）

- **实现 ARMv8 加密扩展 14 条**：AESE/AESD/AESMC/AESIMC、
  SHA1C/P/M/H/SU0/SU1、SHA256H/H2/SU0/SU1。编码掩码由 clang
  `-march=armv8-a+crypto` 全寄存器组合扫描拟合；语义按 QEMU
  `target/arm/tcg/crypto_helper.c` 逐行实现（副本 `build/w27/qemu_crypto_helper.c`）。
  修正 AESMC/AESIMC/SHA1H/SHA1SU1/SHA256SU0 的第二源为 **Rn 域**
  （此前差分框架未覆盖 rd≠rn，若误读 rm 会静默算错）。
- **验证**：`tools/crypto_diff.py 80` → C vs refmodel 1120/1120、
  PMULL 回归 160/160；AES KAT（FIPS-197 Appendix C + cryptography
  128/192/256 随机加解密）ok=83；SHA KAT（FIPS-180 长度组 0..1000 +
  标准串）ok=35；`test_core::test_w27_crypto` failures=0。
- **金标准**：Unicorn 不支持该族；qemu-user 8.2.2 加载 ELF 后首个 TB 前
  静默 exit(1)（证据 `build/w27/qemu-blocked.txt`），运行期交叉验证 skip，
  语义以 QEMU 源码 + clang 编码 + FIPS KAT 支撑；端到端外部 KAT 由
  Android `boringssl_self_test64`（libcrypto.so 内含本族 1000 条指令，
  `build/w27/libcrypto-scan.txt`）承担。
- **id_aa64isar0 0→0x1120**（AES+PMULL/SHA1/SHA2）：此前恒 0 导致内核不置
  HWCAP、libcrypto CE 路径从不执行——这解释了波26 记录的「无 SIGILL 但
  自检失败」。首轮（仅实现指令、isar0=0）Android 仍在 47.33s 触发
  `boringssl-self-check-failed`（`build/w27-android-run.log` L330），
  证实原假设不成立。
- **SHA 语义两处纠正（真实 libcrypto CE 代码实测）**：`SHA1SU0` 为四 lane
  `o_i=D_i^D_{i+2}^M_i`（QEMU helper 只更新两 lane，与实际不符）；
  `SHA1C/P/M` 不回写 Vn.S[0]。另补齐 MOV/FMOV(general) lane↔GPR 族与
  标量 `SHL Dd,Dn,#imm`（CE 路径首批暴露缺口）。工具
  `tools/crypto_guest_kat.py` 直跑提取自 GSI libcrypto.so 的
  sha1/sha256 CE 压缩函数对拍 hashlib 双双 MATCH。
- **Android 次轮（isar0=0x1120，w27k）**：SHA1/SHA256 KAT 通过，推进到
  **48.15s**（secilc 33.1s、second stage 35.9s、apexd-bootstrap 41.5s、
  linkerconfig 失败非致命 42.1s）；仍 `boringssl-self-check-failed`
  （L352，无子项打印，标 skip）。CE 路径执行证据：加密指令 305,499 条、
  PC↔libcrypto.so 偏移精确对应（`build/w27-ce-exec-evidence.txt`）。
- **回归**：make check RC=0（test_core=0、asm 52/52、fpvec 1316/1316）、
  boottest/android_check/stress RC=0、crypto_diff 840/840+KAT 118、
  真实 CE guest KAT 26/26；Debian `--jit 0 --max 2e9` rc=1 err=0、
  归一化串口 identical（239/239），日志 `build/w27-final-make-check.log`、
  `build/w27-debian-{run2.log,compare2.txt}`、`build/w27-guest-kat.log`。
- **工具/文件**：`core/arm64.c`（NF_AES/NF_SHA1/NF_SHA256）、
  `tools/simd_ref.py`（`_crypto`）、`tools/crypto_diff.py`（扩展）、
  `tools/crypto_qemu.py`（新增）、`tests/test_core.c`、
  `docs/research/simd-diff.md` §9、`build/w27-*`。
- **风险/欠账**：qemu 运行期金标缺失；SHA 调度 OpenSSL 窗口序列未复算；
  SM3/SM4/SHA512 未实现（显式非法）；SLUB/oops=warn 沿用旧欠账。

## 20. 波28 L4b 状态（2026-12-19）

- **定位到具体失败子项**：① 第一现场是 **32 位 `boringssl_self_test32`**
  execve ENOEXEC（模拟器 `id_aa64pfr0_el1=0x1111` 仅 64 位 EL0、无 AArch32），
  随后 init 子进程 `_exit(127)` → reboot_on_failure。② 抑制重启后 64 位自检
  首次执行：check1 全 14 KAT 通过，**check2(RSA) 返回 0**；失败链
  `RSA_sign→RSA_private_encrypt→rsa_mod_exp→BN_mod_exp_mont`，模幂结果与
  预期不等（st5/st6/st7）。ECDSA/FFDH 未执行到。
- **修复**：ADCS(W) 进位在和越过 2^32 时漏报 C（Unicorn 差分命中；
  `tools/scalar_isa_diff.py` 修复后 800/800 无差异）；单测
  `test_w28_selftest_service_ok/reboot`。
- **规避（env 门控，欠账）**：`ARMEMU_SUPPRESS_SELFTEST_REBOOT=1` 把 32 位
  exec 失败后的 `exit_group(127)` 改写为 0 并继续向量化，init 视为成功；
  实测越过 48.15s 到 **49.6s**（servicemanager 启动），但 init 随后自行
  exit 127 panic（`st6.log`），未达 zygote。**RSA 根因未修复**，64 位自检仍失败。
- **回归**：make check RC=0（failures=0、asm 52/52、fpvec 1316/1316）、
  test_core RC=0、scalar_isa_diff 800/800；boottest/android_check/stress/
  Debian 基线见 `build/w28/`。日志：`build/w28/st2.err`、`st6.log`、
  `st7.err`、`scalar-diff.log`、`make-check.log`。
- **下一阻塞**：钉死 BN 除法/模幂首个分歧指令（实验性复现：
  `tools/bn_diff_test.py` 直驱 `BN_mod_exp_mont` 对拍 Python pow，e=1 即不一致；
  保真度待 Android/Unicorn 双重确认）。
- **工具/文件**：`core/arm64.c`（探针/规避/ADCS 修复）、
  `tools/selftest_guest.py`、`tools/guest_stubs.c`、`tools/bn_diff_test.py`、
  `tools/scalar_isa_diff.py`、`tools/scalar_enc.S`、
  `tools/boot_android_run.py`（磁盘不再整读，防 OOM）。
- **风险/欠账**：AArch32 完全缺失；规避不修复自检；init 晚期 exit 127 链未查。

## 21. 波29（续）RSA KAT 根因收口（2026-12-20）

- **check2(RSA)=1**：手工装载器直跑 libcrypto `BORINGSSL_self_test`，trace
  `[selftest] ret check2 w0=1`（`build/w29b/check3-fixed.log`）；BN 模幂矩阵
  （512/1024/2048，e=0x10001/3）对拍 Python pow 全 MATCH，Unicorn 复核 MATCH。
- **根因【已钉死】**：`MRS Xt,NZCV`/`MSR NZCV,Xt`（0xD53B4200/0xD51B4200）
  未注册 → MRS 恒 0、MSR 忽略；BN 乘加链 `mrs x10,nzcv` 丢进位致 RSA 模幂错。
  修复前逐指令差分首分歧＝第 10,809,596 条 @`0xfc1d0 mrs x10,nzcv`
  （arm x10=0 vs UC 0x80000000）；修复后 30M 步寄存器/NZCV/内存 CRC 与
  Unicorn 全程全等（`tools/rsa_step_diff.py`，`build/w29b/rsa-step-final.log`）。
- **最小复现**：`subs x0,x0,#1; mrs x1,nzcv` → 修复前 arm=0x0 / UC=0x80000000，
  修复后两侧 0x80000000；单测 `test_mrs_msr_nzcv`。
- **附带修复（check3 ECDSA 路径）**：SBC(S) 的 `b+(1-Cin)` 达 2^64 回绕丢借位；
  MNEG 别名被当 MUL 丢取负。修复后 **Android 自检四个子项全过**
  （check1 14 KAT、check2 RSA、check3 ECDSA、check4 FFDH，`epilogue w0=1`）；
  手工装载器直跑 check3 仍 0（C/UC 全等，疑 RNG 输入缺欠，仅影响实验工具）。
- **Android 新位置**：自检全过后 `cycles=5,199,922,375`、串口 55,701B 至
  **93.997s**，无 reboot/panic；servicemanager/tombstoned/bpfloader/gsid
  运行，keystore2 一次 SIGSEGV 被 crash_dump 正常处理，未达 zygote
  （`build/w29b/android-final.{log,stderr}`）。
- **回归**：`make check` RC=0（fpvec 1316/1316、asm 52/52、enc 53/53）、
  `make boottest` RC=0、`make android_check` RC=0、stress 4/4 PASS、
  Debian `--jit 0 --max 2e9` rc=1 err=0 归一化串口 identical（239/239）；
  bfm_diff 2448/0、scalar_isa_diff 800/0。日志 `build/w29b/`。
- **工具**：新增 `tools/rsa_step_diff.py`；`selftest_guest.py` 补直跑子检查
  库初始化与 check1-skip 隔离补丁；`rsa_kat_guest.py` 标注剩余缺口。
- **风险/欠账**：AArch32 缺失；手工装载器 check1 AES-GCM 不可保真；
  check3 ECDSA 环境性失败；qemu 运行期金标不可用。

## 22. 波30：长跑观测、__bug_table 修复与 zygote 启动（2026-12-20）

- **94s 非停滞**：同镜像 jit0 续跑推进到 guest **107.25s / cycles=
  5,842,764,964**，随后模拟器停机。停机被证实是**假 BUG**：内核执行的是
  `refcount_warn_saturate` 的 `WARN_ONCE`（v6.1 REFCOUNT_WARN），
  `__bug_table` flags=0x909 属 WARN。
- **根因（模拟器缺陷，已修）**：`boot-cmdline.img` 内嵌 Image 的
  `__bug_table` 实测 **11,965 项**，旧实现两处 4096 上限截断，WARN 落点
  （第 6757 号）查无表项 → 误判致命。修复：容量上限 65536 + 查询模式 +
  动态装载（`core/boot.c`）；单测 `tests/test_core.c::test_bug_table`
  新增 5000 项用例（查询长度、第 4097 号 WARN 落点/flags、容量截取），
  failures=0。日志 `build/w30/`。
- **zygote 第一阻塞（实测）**：`ro.crypto.state` 属性不存在 → init.rc 的
  `on zygote-start && property:...` 三分支全不匹配 → 永不 `start zygote`；
  diag rc 证据：75.351s 属性展开失败、88.34s trigger 到达但无 action、
  88.51s boot marker 正常。SELinux 仅允许 vold 写该属性，本机 vold 因
  `/dev/block` 标签缺失 + `/data` 只读失败；build.prop 注入被 AVC 拒绝。
- **处置**：自建 vendor（`tools/android/assets/armemu_{build.prop,force.rc}`，
  经 `make_vendor_img.py --build-prop/--init-rc` 注入）：`ro.zygote`、
  tmpfs 挂 /data、`on boot` 直接 `start netd/statsd/zygote`。不改 system.img。
- **结果【实测】**：`--max 8.2e9` 达 cycles=**8,199,866,344**、guest 150.85s、
  err=0；`... started service 'zygote' has pid 253/333`、
  `app_process64 (212)` 栈深行 → **zygote 进程已启动**。伴生：
  `zygote_secondary`(AArch32) execve 127 → onrestart 反复杀主 zygote。
  稳定性复跑 force4（不启 secondary，`build/w30/zygote-stay-run.log`）：
  cycles=5,599,917,141、guest 102.3s，zygote 存活约 9s 后退出（日志走
  logcat 不可见，未定位）；`ro.zygote=zygote64` 复跑串口停在 55.5s
  （rss-counter BUG）——「常驻」仍未达成。
- **回归**：`make check` RC=0（asm 52/52 jit_fail=0、fpvec 1316/1316）、
  `make boottest` RC=0、`make android_check` RC=0、stress 4/4 PASS、
  Debian `--jit 0 --max 2e9` rc=1 err=0 且 serial_sha256 与基线一致
  （b7da0304…）；新单测 failures=0。
- **风险/欠账**：vendor rc 为 bring-up 旁路（真实链路仍需 vold/crypto/odsign）；
  结构性缺口＝userdata 分区、`/dev/block` 标签、linkerconfig 变量、
  HWC/Gralloc HAL、VINTF manifest、AArch32；JIT Android 长跑疑似预算不推进
  （已弃用 jit1 长跑路径）。

## 23. 波33：zygote 用户态重启循环定位（2026-12-21）

- **直接原因链（实测钉死）**：zygote 每次被杀不是自身崩溃，而是 init
  `onrestart`——`runGfix.tee` L571 `netd (pid182) exited with status 1`
  → L576 `Command 'restart zygote' action=onrestart (<Service 'netd'
  onrestart>:1)` → L578 `zygote (pid185) received signal 9`。
  `/system/etc/init/netd.rc` 明示 `onrestart restart zygote`。
  `ARMEMU_SIGNAL_LOG=1`（新增 nr=129 kill）在 `build/w33/runNet.err`
  记录 init 的进程组 SIGKILL（`nr=129 pid=ffffff52 sig=9` ×N）。
- **上游不稳定源（实测）**：keystore2 SIGSEGV ~2.9s/次（80.5s/85.6s，
  crash_dump 被 SELinux 拒绝 ptrace，无 tombstone）；statsd 反复 exit(1)；
  audioserver 118.3s 死亡触发 onrestart；netd 98.16s exit(1)。
- **根因收敛但未闭环**：netd 死于 `exit_group(1)`；AOSP netd main.cpp 的
  exit(1) 候选＝cgroup v2 控制器路径失败 / `libnetd_updatable_init`
  （DNS resolver APEX dlopen）失败。并发 syscall 归因未解决，不做「已定位」。
- **修复尝试（未采纳）**：`tools/android/assets/armemu_force_w33.rc` +
  `build/w33/vendor-w33fix.img` 把 netd/statsd 延迟到 `apexd.status=ready`，
  实测 **zygote 未启动**（新异常，未定位），故不用于交付；基线仍 w31g。
- **诊断设施（默认关闭，core/arm64.c）**：EL0 abort 环形/窗口日志
  （`ARMEMU_UFAULT_RING/DUMP_ON/WIN_*`）、致命信号与退出日志
  （`ARMEMU_SIGNAL_LOG`/`ARMEMU_EXIT_LOG`，含 kill/tkill/tgkill）、
  按 execve 路径的 syscall 环形追踪（`ARMEMU_TRACE_PROC/RING`）、
  ELF 基址跟踪（实验性）。
- **回归**：`make check` RC=0（asm 52/52、fpvec 1316/1316、memguard=0）、
  `make boottest` RC=0、`make android_check` RC=0、stress 4/4 PASS；
  Debian `--jit 0 --max 2e9` err=0、serial_sha256=`1a298914…d04f0` 与 w32
  同 hash、去时间戳 239/239 行一致（`build/w33/debian-diff-summary.txt`）。
- **风险/欠账**：**未达成 zygote 常驻**；netd exit(1) 分支、keystore2
  崩溃指令归因未闭环；实验 rc 脆弱性；既有结构缺口（HAL/VINTF/userdata/
  linkerconfig/AArch32）照旧。日志与证据见 docs/android/L4B-STATUS.md §30。

## 24. 波34：netd/statsd 死因闭环与四项 ISA 修复（2026-12-21）

- **netd `exit(1)`（实测闭环）**：`main` 分支
  `CgroupGetControllerPath("cgroup2")` 失败 → "Failed to find cgroup v2
  root" → exit(1)（反汇编 `build/w34/main.dis`）。根因＝`/dev` 为 tmpfs、
  `/dev/cgroup_info/cgroup.rc` 继承 `device:s0`，netd 读取被 SELinux 拒
  （runNetTrace.tee AVC）。处置＝自建 vendor CIL 放行 netd 读 device 文件
  （环境旁路；restorecon 未生效）。
- **statsd `exit(1)`（实测闭环）**：linker 找不到 APEX 内
  `libstatssocket.so`（trace 捕获三次搜索路径 + 退出前 stderr 文本）；
  处置＝vendor `/lib64/libstatssocket.so -> /apex/com.android.os.statsd/
  lib64/libstatssocket.so` 符号链接。
- **netd SIGILL ×2**：LD2/3/4·ST2/3/4 后变址（netd+0x74488，
  `ld2 .2d post #32`）、SCVTF(FP-lane)（libnetdutils+0x1b138，
  `scvtf d1,d1`），均已实现并补 fpvec/refmodel/test_core。
- **surfaceflinger/zygote SIGILL ×2**：FMOV 向量立即数
  (`0x0F03F600`)、标量 FMADD/FMSUB/FNMADD/FNMSUB（`0x1F400860`），
  同上补齐。
- **zygote 常驻：未达 >60s**。最长连续 ≈50s；确切阻塞＝surfaceflinger
  SIGABRT（113.7s/138.9s）→ 其 rc `onrestart restart --only-if-running
  zygote` 连带杀 zygote（runFinal2.tee L690–695）。取证跑 runSF.*。
- **回归**：make check RC=0（asm 52/52、fpvec **1316→1435**、memguard=0）、
  boottest RC=0、android_check RC=0、stress 4/4 PASS；Debian `--jit 0
  --max 2e9` err=0、去摘要归一化串口 239/239 一致
  （`build/w34/regress4.log`、`build/w34/debian4-summary.log`）。
- **欠账**：netd CIL allow 触发 plat neverallow（secilc -N 接受）；
  restorecon 未生效原因未定位；HWC/Gralloc/VINTF/userdata/linkerconfig/
  AArch32 等结构缺口照旧；surfaceflinger abort 根因未取证完。

## 25. 波35：surfaceflinger 崩溃定位与图形解耦/落地（2026-12-21）

- **崩溃定性（实测+静态，abort 文本未抓到）**：既有 `build/w34/runFinal2.tee`
  L610/L690 实测 SF SIGABRT（113.7s、138.9s；启动后 ~25.3s），L695 其 rc
  `onrestart restart --only-if-running zygote` 连带杀 zygote。从 GSI 提取的
  `surfaceflinger` 经 `.gnu_debugdata` 解出 19,454 符号
  （`build/w35/mini.elf`/`sym.txt`），候选 fatal 全部为 `__android_log_assert`：
  `SkiaVkRenderEngine::createDirectContexts`→“Could not initialize Vulkan
  RenderEngine!”、`Hwc::HidlComposer`→“failed to get hwcomposer service”、
  `SkiaGLRenderEngine::create`/`GLESRenderEngine::create`→EGL 失败串、
  `initVulkanInterface`→“Could not find a Vulkan 1.1+ physical device”。
  【推断】崩因＝无 Vulkan HAL/ICD 导致 RenderEngine 初始化失败；~25s 延迟
  未定位。运行期取证被工具预算阻塞（见下）。
- **解耦（规避，已实施未运行期验证）**：`armemu_force_w35.rc` 用 init
  `override` 重定义 surfaceflinger，删除 `onrestart restart zygote`；
  镜像 `build/w35/vendor-w35dec.img`（sha256 64022e05…）。真实设备语义欠账。
- **图形第一段（实测 PASS）**：新增裸机 `tools/programs/fb_scanout.asm`
  + `tools/android/fb_dump.py`，扫描区写满并读回校验：`regs_w5=0x46424d45`
  （FBME）、`regs_w6=0x3`、460800 槽 `bad=0 pattern=PASS`、PPM 2764800B；
  接入 `make android_check`。`boot_android_run.py` 增 `--fb-out`。
  **不是** Android 合成出画，dummy HWC/Gralloc/SwiftShader 仍缺。
- **zygote 稳定性**：本波未达 >60s、未取得新运行期验证。确切阻塞＝本环境
  模拟器吞吐 ~3M insn/s（实测紧循环 5e7 insn/16.8s），Android 全 boot
  ~9e9 cycles≈50min，单次工具调用 ≤10min。
- **回归**：`make check` RC=0（test_core failures=0；asm 53/53；fpvec
  1435/1435；enc 53/53；memguard=0；fb PASS）、`make boottest` RC=0、
  `make android_check` RC=0、stress 4/4 PASS；日志 `build/w35/reg_*.log`。
- **欠账/下一阻塞**：SF abort 文本与 ~25s 延迟根因；HWC/Gralloc/Vulkan/
  VINTF/userdata/AArch32 结构缺口（方案与工作量级见 L4B-STATUS §32.5）；
  override 效果待运行期验证。未改 core/、未改 GSI system.img、未 commit。

## 26. 波36：Android 长跑提速（2026-12-22）

- **归因（实测）**：内核早段每指令 1.0 次取指 + 0.34 次数据 **MMU 全表遍历**
  （2e8 步 269M 次 walk、606M 描述符读），FP/NEON 双解码链每条整数指令都跑，
  设备模型 128 线 GIC 扫描。gprof：step 46%、mmu_walk_cached 13–19%、
  machine_step 9–14%、wave7a 解码 ~20%。工具 `tools/diag_w36_sample.c`，
  日志 `build/w36/sample-j0-*.log`/`sample-pg*.log`。
- **优化（实测收益）**：TLB（单组 8192×4，PT 页写/映射上下文失效，命中
  95–98%）、EL0 取指预检与取指翻译合并、FP claim/sysreg 查找缓存、
  machine_step 快路径+gic 幂等守卫、RAM 快路径（跳过 MMIO 扫描+按宽 memcpy）、
  JIT 键屏蔽 ASID。2e8 内核段 8.5→15.6 M insn/s；3.5e9 长跑 466.7→285.0s
  （7.50→12.28 M）；5e9 462.3s=10.82 M（用户态后段更慢）。
- **JIT：维持默认关闭**。同构建 jit on/off 2e8=24.5/13.0s；jit=1 3.5e9 超
  580s 未完成。根因是 PT 写触发的整体 flush 抖动+容量回退，不是覆盖 alone。
- **zygote 稳定性（实测，仍未达 >60s）**：8.3e9 连续跑最优 wall=647.1s、
  **12.83M insn/s**（首跑 693.8s/11.96M）；guest ~90s zygote 启动，但
  netd 于 guest 117.5s 死亡经其 `onrestart restart zygote` 连带重启 zygote
  （119.2s/143.3s），未达连续 ≥60s。本波加的 netd override 运行期未见效
  （init override 未替换原动作，与 §32 未核验一致）；阻塞为服务崩溃链，非吞吐。
  目标差距：9e9 约需 ~11.7min（目标 ≤10min/15M），相对基线 ~3M→50min 缩短 ~4×。
- **回归**：make check RC=0（asm 53/53、fpvec 1435/1435、enc 53/53、
  memguard=0、fb PASS）、boottest RC=0、android_check RC=0、stress 4/4 PASS；
  Debian `--jit 0 --max 2e9` serial_sha256=`1a298914…d04f0` 与 w33 逐字节
  一致；Android 2e8 串口 sha 与基线相同。日志 `build/w36/reg-*.log`、
  `build/w36/debian-run.log`。
- **环境规避**：新增 `tools/android/assets/armemu_force_w36.rc`（SF 继承 +
  netd override）与 `build/w36/vendor-w36dec.img`；netd override 实测未见效，
  保留作 init 语义取证，真实设备语义欠账。
- **欠账**：SMC 页粒度失效（代码页/PT 页分别失效 + PT→TB 反演索引）；
  TLB 全局 epoch 失效偏保守；JIT 代码缓冲/TB 容量；`g_fpdc/g_syscache` 单例。
  未改 GSI system.img、未 git commit/push。

## 27. 波37：zygote 单次连续常驻 ≥60s（2026-12-22）

- **override 根因（实测+反汇编）**：init `ServiceParser::EndSection` 拒绝
  跨 treble 边界的 override（system↔vendor）；netd/SF 均为 system 服务，
  故 `/vendor/etc/init/*.rc` 的 `service ... override` 永远不生效。w36 仍
  执行系统 netd.rc 的 `<Service 'netd' onrestart>:2 restart zygote_secondary`。
- **本轮 netd 死因（实测）**：netd 无自身 exit/SIGILL；其 SIGKILL 发生在
  zygote 死亡之后（zygote.rc `onrestart restart netd` 级联）。与波34 的
  `exit_group(1)` 分支不同。zygote 的直接杀手仍是 SF SIGABRT→其 rc
  `onrestart restart --only-if-running zygote`；本波 vendor rc 以
  `stop surfaceflinger`（running/restarting 触发器）切断，SF 实测只 exec 一次。
- **ISA 修复 ×3（EL0 undef→SIGILL）**：SIMD&FP `LDR(literal)` S/D/Q
  （现场 0x1C0008E8）、`FCVTZS/ZU` 标量 FP-lane 目的（0x5EA1B801）、
  `SHLL/SHLL2`（0x2E213820）；test_core 新增 3 组单测（编码 clang +
  Unicorn 语义对拍）。
- **zygote 连续常驻（实测）**：w37h 107.98→~176.4s≈68.4s；w37i
  107.98→~174.5s≈66.5s（`build/w37/long-j0-w37{h,i}.tee`），均 ≥60s。
- **下一阻塞**：zygote ~175s `exit_group(0)`（cyc=9,439,020,121；无新
  undef），疑 system_server/PackageManager 崩溃级联；keystore2 SIGSEGV、
  audioserver SIGSEGV 风暴仍在。需 `ARMEMU_TRACE_PROC=app_process` 定向取证。
- **结构修复**：`make_vendor_img.py` 增 `--file/--symlink` 及注入路径
  xattr 烧制（`/vendor/lib64` unlabeled 致 statsd linker 找不到
  libstatssocket.so 的问题纳入可复现构建）。
- **回归**：make check/boottest/android_check/stress RC=0（asm 53/53、
  fpvec 1435/1435、memguard=0、fb PASS）；Debian serial_sha256=
  `1a298914…d04f0` 同基线。日志 `build/w37/reg-*final*.log`。
- **欠账**：停 SF 属 headless 规避（无图形合成）；真实设备应提供 Vulkan/
  GLES RenderEngine 或 HWC/Gralloc HAL；system 服务 onrestart 无法经
  vendor override 修改。未改 GSI system.img、未 git commit/push。

## 28. 波38：~175s zygote 死因闭环（BouncyCastle fatal）与 logcat console 通道（2026-12-22）

- **事件链（实测，w38d）**：zygote VM init 成功（`START ZygoteInit`/`Using default boot
  image`）→ `preloadClasses()` 期 BouncyCastle `ASN1ObjectIdentifier.doOutput` 对
  `"1"` 调 `Integer.parseInt` 抛 `NumberFormatException`（PKCSObjectIdentifiers.<clinit>）
  → `System zygote died with fatal exception` + `Shutting down VM` → VM 关停期
  `Jit thread pool` SIGSEGV（SEGV_ACCERR @0x726da690，`ClassLinker::LinkMethods…`
  ← `ZygoteVerificationTask::Run`）→ init ~177s 重启 zygote。**system_server /
  PackageManager 从未启动**；波37「system_server 崩溃级联」推测否定。
- **非 JIT 因素（实测）**：`dalvik.vm.usejit=false` 下同一异常复现（w38e/f）。
- **二次非必现风险（实测）**：w38c 一次 libopenjdk `JNI_OnLoad` 注册
  `java.io.Console.encoding()` 抛 NoSuchMethodError → `Runtime::Abort`；同配置
  w38d/e/f 未复现。
- **取证通道（实测可用）**：`logcat -b main/events/crash -f /dev/console` 可把
  Java 日志实时打到串口；`-f /dev/kmsg` 仍 exit 1（未定位）。新增
  `tools/android/assets/armemu_force_w38d.rc` + vendor CIL（console_device/
  kmsg_device、zygote→vendor_file 读）。
- **诊断设施（core/arm64.c，默认关）**：`ARMEMU_EXIT_COMM`（按内核 per-cpu
  `__entry_task` 扫描 comm 归因）、`ARMEMU_TRACE_DUMP_ZERO`、
  `ARMEMU_EXIT_RING_LO/HI`、`ARMEMU_EXIT_RING_ONLY_EXIT`。
- **回归**：make check/boottest/android_check/stress 全 RC=0（asm 53/53、
  fpvec 1435/1435、failures=0）；Debian `--jit 0 --max 2e9` serial_sha256=
  `1a298914…d04f0` 与基线完全相同。日志 `build/w38/reg-*`、`rc.txt`。
- **下一阻塞（方案见 §38.4）**：primary＝隔离 `Integer.parseInt("1")` 是否被误执行
  （自建最小 DEX 已备，低负载窗口重跑；若失败用 Unicorn 对拍 parseInt/charAt）；
  次要＝console.encoding ABORT 复现统计；后续才是 system_server 阶段的 VINTF/HAL
  缺口。**未越过 175s，未宣称进入 system_server。**
- **欠账**：隔离实验本轮因共享容器负载（load avg 20–29，模拟器仅 ~15–20% CPU）
  未跑完；停 SF headless 规避延续；未改 GSI `system.img`、未 git commit/push。

## 29. 波39：修复 zygote parseInt("1") NumberFormatException——SDIV W 符号扩展（2026-12-22）

- **根因（实测，确定性 ISA 缺陷）**：`core/arm64.c` 的 `SDIV Wd,Wn,Wm` 把两个
  32 位操作数零扩展为 64 位再做有符号除法；ARM 语义要求符号扩展。第一现场＝AOT
  `java.lang.Integer.parseInt(String,int)` 的 `sdiv w24,w3,w2`
  （`-2147483647 / 10`）：模拟器得 `+214748364`，正确 `-214748364`；后续溢出预检
  `result < multmin` 首迭代成立 → 对 `"1"` 抛 `NumberFormatException`，导致
  zygote preloadClasses 期 BouncyCastle `<clinit>` 致命异常、VM 关停（§38 死因）。
- **定位方式（实测）**：从 GSI `system.img` 经 `/system/system_ext/apex/com.android.art`
  取 `boot.oat`，用 `.gnu_debugdata`（xz）解出符号表，capstone 反汇编实际执行的
  AOT 代码；抽取 parseInt+digit 原始机器码裸机运行（伪造内联 String/TLS），
  模拟器 vs Unicorn 逐指令对拍，锁定 `sdiv` 后 `b.lt` 分歧。与 ART/Dex 数据无关
  （Unicorn 同字节正确、消息正常打印 "1"）。
- **修复（已改 `core/arm64.c`）**：SDIV 按 `is64` 区分 W/X 符号扩展，并收口
  `INT_MIN/-1==INT_MIN`。修复前 `git archive HEAD` 重建库 → 同一 AOT 序列
  `x24=214748364` 进 throw；修复版 `x24=0xF3333334` 返回 1（`sdiv-prefix-vs-fixed.log`）。
- **测试**：`tests/test_core.c::test_sdiv_w_sign`（W 四方向+X）；
  `tools/sdiv_w_unicorn_diff.py`（模拟器 vs Unicorn 5/5）；AOT 序列对拍
  （`build/w39/parseint-aot.log`）。回归：make check/boottest/android_check/stress
  全 RC=0（asm 53/53、fpvec 1435/1435），Debian sha `1a298914…d04f0` 同基线。
  日志 `build/w39/reg-*`、`rc.txt`。
- **下一阻塞（实测）**：zygote 长跑复验受共享容器负载阻塞——`build/w39/run_w39a.sh`
  在 load 24→37 下 guest 仅推进到 **91.7s/≈33min wall**，而失败点在 ~157s；
  主动中止（`long-j0-w39a.partial.tee`），**未取到 preload 越过的端到端证据，不宣称**
  （指令级/AOT 字节级已闭环，见上）。下一实验＝低负载窗口（load<10）重跑同脚本。
  次要非必现 ABORT/Jit-thread-pool SIGSEGV 仍待低负载统计。
- **欠账**：未改 GSI `system.img`、未 git commit/push；W 形有符号指令未做全量审计。

## 30. 波40：W 形有符号指令全量审计（Unicorn 金标）与两处确定性缺陷（2026-12-22）

- **审计（实测）**：`tools/w_signed_diff.py` 以 Unicorn 2.1.4 为金标，86 族（W/X）
  ×（directed+200 随机）=17246 例，比较 X0–X30/NZCV/PC；编码器自检 64/64 与 clang
  汇编一致。命令 `python3 tools/w_signed_diff.py --rounds 200 --seed 4040`
  → `build/w40/audit_w_signed_r200.log`。修复前命中 2 处，修复后 **17246/17246 一致**。
- **缺陷①（已修）**：`SMSUBL/UMSUBL` 缺减法——DISP_57 忽略 bit15，把 SUB 变体当
  SMADDL/UMADDL 加执行；修复前 `smsubl_w 17/20`、`umsubl_w 20/20` 分歧。
- **缺陷②（已修）**：`ADDS/SUBS W` 扩展寄存器形式用未截断 64 位源算 C/V；
  `adds w20,w3,w2,sxtx#1` emu NZCV=0 vs Unicorn 0x2。修复前 `adds_ext_w 13/30`、
  `subs_ext_w 6/31` 分歧。修复=扩展+移位后 `if(!is64) b&=0xFFFFFFFF`。
- **单测（实测）**：`test_maddl_sub_variants`（ADD/SUB 两向）、
  `test_adds_ext_w_flags`（ADDS/SUBS 结果+标志），随 `make check` failures=0。
- **两异常定性（实测）**：console.encoding ABORT＝非必现启动期 JNI 注册失败
  （w38c 1 次；ART 类转储反证方法存在）；Jit thread pool SIGSEGV＝primary fatal 后
  2–3s 关停并发 secondary（d/e/f 均 `Shutdown thread` 状态）。SDIV 修复后 primary
  应消失，secondary 预期随之消失，待低负载复跑确认。
- **回归（实测）**：make check/boottest/android_check/stress 全 RC=0（asm 53/53、
  fpvec 1435/1435、failures=0）；Debian `--jit 0 --max 2e9` 见 `build/w40/rc.txt`。
- **下一阻塞**：zygote preload 端到端复验仍受负载阻塞（本轮 load 1min 在 26–68 波动，
  未跑长跑）；已布防 `build/w40/watch_low_load.sh`（load<12 自动跑 `run_w40_zygote.sh`），
  触发后补 guest 越过 ~157s 的证据与 system_server/PackageManager 方向。
  **不宣称 preload 已越过。**
- **欠账**：无 QEMU，Unicorn 唯一金标；未改 GSI `system.img`、未 git commit/push。

## 31. 波41：SIMD/标量 FP 全量差分审计（Unicorn 金标，负载无关）

- **审计（实测）**：新增 `tools/w41_simd_diff.py`，单指令程序经 shim 注入
  V0–V31/FPSR，与 Unicorn 对照 X1–X30/V0–V31/NZCV/FPSR/PC；编码器自检 125/125
  与 clang 汇编一致。终审 `--rounds 120 --seed 4141` → `build/w41/audit-final.log`：
  **103 族 12458 例 0 分歧**（12337 语义一致 + 121 双侧同判非法），每族 ≥120。
- **修复 17 处确定性缺陷**（`docs/research/simd-diff.md` §10.3 逐条含 file:line）：
  ADDV/ADDP 门歧义、SMULL2 等高半源越界、FP pairwise/across 门漏 bit23、
  SADALP/UADALP 误饱和、FMAXNMV 归约顺序、FMA NaN 选择与取反序、FCVTZS_R 宽度、
  FMOV 就地清零、FCCMP E 位/条件门控、向量 FCMxx IOC、USHR/SSHR shift=esize UB、
  ADDP `.1d`、cond=0xF、双 QNaN 取 Rn。
- **双向单测**：`test_w41_simd_fp`（11 组）随 make check failures=0。
- **回归（实测）**：make check RC=0（asm 53/53、fpvec 1435/1435、memguard=0）；
  boottest/android_check/stress RC=0；Debian 真核 serial sha 见 §41。
- **skip**：向量 pairwise FP 3-same、ABS/SQABS/SQNEG、FMULX、FMLA/FMLS、FP16、
  非默认 FPCR(DN/FTZ) 未实现或未注入；加密簇不在本轮。
- **欠账**：Android 长跑/zygote preload 复验仍受负载阻塞；未改 GSI system.img、
  未 git commit/push。

## 32. 波42：复验 zygote 越过 preload（按元素 FP 缺口闭环）

- **分支**：开工 load1=9.48<12，走 A（低负载长跑）；编辑/回归期间负载升至 16，
  未再叠加第二根长跑。w40 已有的低负载 run 作为修复前基线引用。
- **w40 基线（实测，二进制先于波41）**：`build/w40/run_w40_zygote.sh` 跑满 9.9e9
  cycles；zygote kernel 166.4s 被 SIGILL 杀，第一现场 `insn=0x0F8190A1`
  = `fmul v1.2s,v5.2s,v1.s[0]` 落 EL0 undef（tee L2710）。
- **修复（实测）**：新增 `NF_FELM`（FMUL/FMULX/FMLA/FMLS 向量+标量）、
  `NF_ABS`（ABS/SQABS/SQNEG 饱和+QC）、`NF_PWFP`（pairwise FP 三操作数），
  并补向量 FMA before-rounding tiny 的 UFC；`core/arm64.c` +267 行。
- **差分审计（实测）**：`tools/w42_simd_gap.py --rounds 2000 --seed 4242`
  → PASS=5036 / FAIL=0 / BOTH-ILLEGAL=200 / ORACLE-ANOMALY=9 /
  RESIDUAL-UFC=4（`build/w42/audit-final.log`）。FP16 显式非法（Unicorn 亦不支持）。
- **preload 复验（实测）**：`build/w42/run_w42_zygote.sh --max 11e9` →
  cycles=10,999,835,001、wall 1451.2s、err=0；**无 undef/SIGILL/NFE**，
  zygote 存活至 guest kernel **[202.528]s**（logcat 00:03:21.9），
  已越过原 ~175s 失败点与 w40 的 166.4s 死亡点。
- **边界（如实）**：preloadClasses 未完成（末次仍是类加载日志，未见
  `Preload done`），system_server/PackageManager 方向未到达；下一窗口需
  `--max` ≥15e9 续跑。
- **单测/回归**：`test_w42_felm`+`test_w42_gap` failures=0；回归终表见
  `docs/android/L4B-STATUS.md` §42.5 与 `build/w42/rc.txt`。
- **欠账**：Unicorn 唯一金标且 FMULX(0×∞) 异常；未改 GSI system.img、未 git commit/push。

## 33. 波45：定位 keystore2/audioserver SIGSEGV(fault 0x0)（keystore2 链已消）（2026-12-23）

- **audioserver（实测+符号化）**：tombstone 栈
  `#00 pc=0x44498 libaudioflinger.so android::AudioFlinger::AudioFlinger()+2812`
  ← `audioserver main.cfi+236`；故障指令 `ldr x20,[x19]`（x19=0）。
  `x19` 来源为 `DevicesFactoryHalInterface::create()` 的 sret；前置日志
  `FactoryHal: Found no HAL version, main(Device) null null!`；源码链
  `FactoryHal.cpp::createPreferredImpl` 无服务时 `return nullptr`，
  AudioFlinger ctor 直接 `mDevicesFactoryHal->getHalPids()`。
  根因＝②服务缺失（本环境无 audio HAL），**非模拟器访存缺陷**。
- **keystore2（实测+源码+反汇编）**：每次崩前仅 getDeviceHalManifest 失败三连
  （`/vendor/manifest.xml` 不存在）；libvintf `details::Get()` 失败置
  `object=nullptr`，keystore2 `vintf.cpp::get_hidl_instances()` 无检查解引用；
  libvintf `getHidlInstances` 首条 `0x6c0c4 ldr x13,[x0]` → FAR=0。
  二进制调用链：0xc84b8（参数 `android.hardware.keymaster`/`IKeymasterDevice`）
  → 0x195390 → 0x1954e0 GetDeviceHalManifest → 0x19551c getHidlInstances。
- **linkerconfig SIGABRT**：`SANITIZER_DEFAULT_VENDOR is not defined`，
  与 HAL/VINTF 不同族，未处理。
- **修复（已落地）**：`tools/android/assets/vendor_vintf_manifest.xml` +
  `make_vendor_img.py` 写入 `/vendor/etc/vintf/manifest.xml`（xattr
  `vendor_configs_file`）+ VENDOR_CIL 放行 `crash_dump→keystore` ptrace。
  产物 `build/w45/vendor-w45.img` sha256 `6f0a9995…3e340`。
- **验证（实测）**：`build/w45/long-j0-w45.{tee,json}`，6e9 cycles /
  wall 516.4s / err=0：**Fatal signal 11=0、fault addr 0x0=0**；
  manifest `Successfully processed`；crash_dump 首次产出 keystore2 tombstone；
  keystore2 转为 SIGABRT（缺 KeyMint TEE：`service.rs:69 mandatory security
  level TEE` → `globals.rs:335 Cannot connect to Keymint`）。
- **边界**：跑 B `--max 7e9` 实测 audioserver 仍 SIGSEGV@0（FactoryHal null；
  tombstone pc=0x44498 与 w43 同构）；keystore2 无 SIGSEGV。preload 完成点本波未重跑。
- **下一阻塞/方案**：audio HAL stub（1–2 人日）或 headless `stop audioserver`
  降噪；KeyMint/Keymaster HAL（数人日）或停 keystore2；低负载 ≥15e9 续跑 preload。
- **欠账**：未改 `core/`（无需 make check 全量，未跑）、未改 GSI system.img、
  未 git commit/push。

## 34. 波46：清除服务重启噪声 + 冲 `Preload done`（未取得，2026-12-23）

- **负载分支**：开工 loadavg=23.70/4 核 → 分析期 15–18；按约定长转后台
  （setsid/nohup），离线取证+配置为主。
- **降噪（实测修正）**：Android 14 init 的 `ServiceParser::EndSection` 对跨 subcontext
  的 override 直接报错——`"service 'X' overrides another service across the treble
  boundary."`（vendor rc 无法覆盖 /system 服务）；w46 中 audioserver/keystore2
  uid 仍为 1041/1017（原定义），原 class 自启不受影响。w46 的
  `on property:init.svc.<svc>=running -> stop` 触发器两次运行均未观测到触发
  （仅 zygote 触发器有输出，原因未定位）。w46b 改两路：① early-init
  `setprop persist.init.dont_start_class.early_hal 1`（init `do_class_start` 首先
  检查该属性；本 GSI early_hal 仅 keystore2/system_suspend）；② 通配触发器+状态打印。
- **linkerconfig**：`SANITIZER_DEFAULT_VENDOR is not defined` SIGABRT 属 init
  **builtin**（`update_linker_config`，字符串实测于 system.img `init` builtin 表），
  每跑 ~2 次、非重启循环；无法用 service override 停，单列残留。
- **冲 Preload（实测失败）**：`build/w46/long-j0-w46.tee`（后台 --max 40e9，主动中止于
  guest 280s）：`-Xusejit:false` 生效（L1432/L1646），zygote `begin preload`
  （00:02:31.748）→ `Preloading classes...`（00:02:43.629）→ **guest ~215s 被
  Jit thread pool SEGV/SEGV_ACCERR far=0x726da690 打死**（L2933），tombstone
  pc=libart `LinkMethodsHelper<8>::LinkMethods`（偏移 0x2846dc=`ldr w8,[x22,#8]`，
  x22=0x726da688）。**关 JIT 不能规避**，与 w38/w43 同构；这是当前真正阻塞。
- **取证进展（实测）**：w46trace 复现崩溃但 ufault ring=16384 被 crash_dump 自身故障冲刷；
  w46b（ring=262144+窗口）**命中第一现场**：`[ufw] cyc=11366506377 pc=… far=481509e06
  insn=b9400529 fsc=5`＝`ldr w9,[x9,#4]` 读野 ArtMethod*（x9=0x481509e02）；
  栈 `MethodNameAndSignatureComparator::HasSameNameAndSignature+176` ← `LinkMethods+39524`。
  w46（ACCERR 0x726da690）与 w46b（MAPERR 0x481509e06）**同线程不同野值**——非确定性
  数据损坏形态，根因未定到具体 ISA/访存缺陷，不宣称已修复。
- **触发器根因（实测）**：vendor rc action 在 vendor_init 域执行；`init.svc.<svc>` 中
  audioserver/keystore2/netd 走 private 前缀，vendor_init 读被 AVC 拒（触发器从不触发）；
  `persist.init.dont_start_class.*` 属 default_prop，vendor_init 写也被拒。已在
  `make_vendor_img.py` VENDOR_CIL 放行读/写（vendor-w46c/d）。
- **降噪定稿（w46d 实测，`--max 8e9`/wall 650s/err=0）**：全程 keystore2 **0 启动**
  （dont_start_class.early_hal），audioserver 首次崩溃后即被精确触发器 stop；
  去重后独立 Fatal 仅 4 起（audioserver×1、Jit×1、linkerconfig×2）。对照 w43 16e9：
  keystore2×66+audioserver×17。残留：linkerconfig builtin abort（每跑 2–3 次）。
  注意：通配触发器+无条件 stop 会自激（w46c 实测 ~1147 次 stop），必须精确状态触发。
- **回归**：`make android_check` RC=0（`build/w46/reg-android-check.log`）、
  `make boottest` RC=0（`build/w46/reg-boottest.log`）；未改 `core/`，其余快速项未跑。
- **低负载正式跑（w46e）**：vendor-w46d、`--max 16e9` → cycles=15,999,785,978 /
  wall 1388.6s / err=0；三个 zygote 周期 Jit 崩溃 far=`0xdfaf3e70`/`0x726da690`/
  `0x220a0042`（tee L1650/L3550/L5536），无 `Preload done`，keystore2 全程 0。
- **欠账**：未改 GSI `system.img`；未 git commit/push；`Preload done`/system_server
  方向未到达；headless 停 SF、tmpfs /data、关 JIT、vendor_init CIL 放行均为环境旁路。

## 35. 波47：定位 LinkMethods 野指针（未清除，根因收窄，2026-12-23）

- **结论（实测）**：`Preload done` 仍未取得；preload 仍在 guest ~130s 被 Jit thread pool
  `LinkMethods` 以 `far=0xdfaf3e70` 打死（w47a/c/f 三次同配置同 far，确定性）。
- **排除项（实测）**：① 指令译码——18 条现场精确编码 + 360 条随机 LDR/STR/LDP/STP 对拍
  Unicorn，X0–X30+内存 0 分歧；② SMC/JIT——`--jit 0`，取指直读 `e->mem`，无代码缓存。
- **新增探针（默认关闭，`core/arm64.c`）**：per-thread 寄存器写历史（键＝TPIDR_EL0，
  `ARMEMU_VALHIST_*`）、按值/VA/PC 存储监视（`ARMEMU_STOREW_*`）、FAR 命中全寄存器+
  内存转储（`ARMEMU_UFAULT_DUMP_FAR`）、`ARMEMU_TLB_OFF`。
- **x9 来源链（实测）**：`x9=[x22]`（libart+0x2846f8，32 位压缩类引用）→ far=0xdfaf3e70；
  `x22=class->methods_[idx]`，由 LinkMethods 内 NEON 拷贝循环从 `class->methods_` 复制，
  写出者 libart+0x27aee0 `str q0,[x5,#0x40]`（源 `[x11+0x40]`，x11=`[x8+0x80]`，x8=x0=0x730f1af8）。
- **决定性证据（实测）**：`0x726da688` 起 0x80 字节与 `/system/framework/arm64/boot-framework.oat`
  文件偏移 0xb9688 **逐字节一致**（映射基址 0x72621000）；且该 VA 区间全程 **0 次 CPU 写**
  （ARMEMU_STOREW_VA），`0xdfaf3e70`/`0x726da688` 崩溃前无按值命中——该 ArtMethod
  从未被链接/重定位写入，ART 读到的是 OAT `.rodata` 原始文件字节。
- **定性（推断）**：非 ALU/访存指令错，属「镜像/OAT 映射内容与 ART 预期不符」；
  尚需区分 (a) 镜像/OAT 重定位缺写 vs (b) 页缓存/匿名页复用或页表/DMA 一致性。
- **回归（实测）**：`make check` RC=0（asm 53/53、fpvec 1435/1435、enc 53/53、SELFTEST/
  BOOTIMG PASS、memguard/virtio failures=0）、`make boottest` RC=0、`make android_check`
  RC=0、stress 4/4 PASS、Debian serial_sha256=`1a298914…04f0`（与基线逐字节一致）。
- **下一阻塞/方案**：① guest `/proc/zygote/maps` 判定 0x726da688 是文件映射还是 anon heap
  （0.5 人日）；② 若是文件映射，对 `RelocateInPlace<8>`/`OatFile` 重定位路径做差分，
  核对 ImageHeader ArtMethod 段地址（1–2 人日）；③ 若是 anon，查页缓存复用/零页与
  virtio DMA 一致性（1–2 人日）。修复后重跑 ≥15e9 冲 `Preload done`。
- **欠账**：未改 GSI `system.img`；未 git commit/push；既有环境旁路（headless 停 SF、
  tmpfs /data、关 JIT、vendor_init CIL）延续；临时 vendor rc `armemu_force_w47h.rc`
  与 `build/w47/vendor-w47h.img` 为实验残留，未用于正式路径。

## 36. 波48：mmap/映射语义审计与 boot image 映射定位（preload 未越过，2026-12-23）

- **结论（实测）**：`Preload done` 仍未取得；w48b 同点同 far=0xdfaf3e70 崩溃
  （tee L1650，cycles=8,199,890,323/wall 1080.8s）。
- **mmap 分层核对（实测）**：arm-emu **无 guest mmap syscall 实现层**——EL0 SVC→真实
  guest Linux（android14-6.1）；mmap/mprotect/munmap/mremap/madvise/brk/memfd_create
  由内核实现，模拟器只做 MMU stage-1 翻译、内存后备、异常注入。宿主侧 mmap 仅 JIT
  codebuf 与 guest RAM 后备；`tools/guest_stubs.c` stub 不在 Android 路径。
- **映射来源（实测）**：`0x726da688`＝ART 自建文件映射：
  `cyc=5620047946 mmap(0x72621000,0x1e8000,R,MAP_PRIVATE|MAP_FIXED,fd=boot-framework.oat,off=0)`
  →ret 0x72621000（nohup-w48b.out L35023/L35024）；VA-base=0xb9688 落 `.rodata`，
  内容逐字节=OAT 文件；PA=0x76431688。
- **布局自洽（实测）**：解压镜像 anon 0x70e23000（boot.art）/0x7118e000（fw.art），
  delta=+0xE23000；ImageHeader 期望 oat=0x717fe000+delta=0x72621000＝实际。
  ⇒ 排除「模拟器 mmap 语义导致 ART 布局错乱」。
- **坏指针归因（实测）**：位于 guest 堆 `class->methods_` 数组（class PA 0x4872aaf8、
  methods_ PA 0x763d2420）；直读含已重定位（0x710c03c0）、未重定位（0x7029d3c0、
  0x71ee33c0）与 OAT 地址（0x726da688）混和 → 问题在 ART 方法表/重定位状态。
- **修复（本波）**：`mmu_top_level` 改为 `(va-4)/9` 层级（修 VA_BITS<31 确定性缺陷）；
  新增 `test_mmu_levels_w48`（VA25 2 级/VA48 4 级双向）；新增 `ARMEMU_MMAPLOG*`
  与 `ARMEMU_STOREW_PT_REGS` 探针（默认关闭）。
- **回归（实测）**：`make check` RC=0（failures=0、asm 53/53、fpvec 1435/1435、enc 53/53、
  memguard/virtio failures=0）、`make boottest` RC=0、`make android_check` RC=0、
  stress 4/4 PASS、Debian serial_sha256=`1a298914…04f0`（与基线逐字节一致）。
- **下一阻塞/方案**：存活期 `art\n` 扫描＋崩溃现场 ArtMethod 字段（0x710c03c0→
  0x710a7e90/0x722c7040）证实解压镜像内部指针**已重定位**、无写丢失；下一步用
  `ARMEMU_STOREW_VAL=0x7029d3c0`/`0x726da688` 抓 `methods_` 数组写出者归因 ART
  构建逻辑（0.5–1 人日）；若涉及未建模语义（AF/XN/UXN/PAN/DBM）再评估实现。
  修复后重跑 ≥15e9 冲 Preload。
- **欠账**：未改 GSI `system.img`；未 git commit/push；环境旁路延续；AF/XN/UXN/PAN/DBM
  未建模；`guest_stubs.c` mmap stub 语义简化。

## 波50（2026-12-23）：libphonenumber 资源查找链取证——排除 bootclasspath/资产，锁定名字缓冲确定性问题

- 状态：**Preload done 未取得**；本波未改 `core/`（仅新增 `tools/diag_w50.c`、
  `tools/diag_w50_memcpy.c`），§49.5 回归基线不变。复现确定（同残片、同 cyc 窗口）。
- 关键结论：①VMClassLoader handlers 覆盖全部 35 个 BOOTCLASSPATH jar（含 ext.jar）；
  ②getResource A 循环在 ext.jar（第 8 个 handler）`getEntry("…/map_data")` 成功；
  ③失败在 connect() 二次 getEntry：传入名字缓冲出现「部分写+残留」
  （`com/android/i18n/phonenumb\0…\0/phonenumbers/ti_data`）→ handle=0 →
  IOException 被吞 → getResourceAsStream=null → NPE → zygote 死（guest 02:14.4，
  cyc≈7.311e9）。④bionic memcpy 例程隔离差分 48 例全对（`build/w50/memcpy_matrix.txt`），
  排除拷贝指令；问题在上游名字源缓冲构建。
- 证据：`build/w50/w50-diag15.err`（ge/zipcnt）、`w50-diag17/19/22.err`（PA 读写史）、
  `w50-diag*.serial`（NPE）、`build/w50/memcpy_matrix.txt`。
- 下一波：dump 并反汇编 PC=0x783fb4fa7c 所在函数（映射 R@0x783fa08000 len 0xbe7f4 /
  RX@+0xc0000 len 0x1087c0，fd 标签不可信），对其调用链做寄存器级 Unicorn 对拍；
  或回溯 String/char[] 对象头三字段的首个错误写入者。修复后按 §49.5 全套回归 + 冲 Preload。

## 波53（2026-12-24）：清除 ISystemSuspend 等待 + libm hypot FNMUL 修复

- 状态：**ISystemSuspend/default 等待已清除**（system_server 越过 waitForService，
  进入 `startBootstrapServices`）；libm FNMUL 修复后 DMS 不再 SIGILL；
  **PackageManager 仍未取得**，当前阻塞＝system_server 等待 `SurfaceFlingerAIDL`
  （headless 停 SF；GSI SF 缺 HWC 启动必 SIGABRT，§31.6/§32.5）。
- 关键结论：①【实测】等待者＝system_server 主线程，servicemanager lazy-start 因
  服务未注册失败；②【实测】GSI 本身含 suspend AIDL/HIDL 服务与 VINTF 声明，根因是
  我方 w46b rc 的 `persist.init.dont_start_class.early_hal=1` 把 `early_hal`
  class（仅 system_suspend + keystore2）整类禁启（`ARMEMU_TRACE_PROC` trace-open=0）；
  ③【实测】处置＝w53 rc 在 `on late-fs` 显式 `start system_suspend`（绕 dont_start
  机制、保留 keystore2 不自启），run-t2 实证服务注册；④【实测】t3（12e9/wall
  860.3s/err=0）system_server 越过后撞 libm `fnmul` SIGILL；⑤修复＝core/arm64.c
  标量 FNMUL 解码（`0x7F20FC00==0x1E208800`）与执行（乘积位型翻符号），Unicorn
  oracle（build/w53/oracle_fnmul.log，23 例）+ 单测 test_scalar_fnmul_w53（8 断言）。
- 证据：`build/w53/run-{t1,t2,t3}.tee/json`、`build/w53/oracle_fnmul.log`、
  `build/w53/mkvendor.log`（vendor-w53.img sha256 `8f7d72c0…b764`）、
  `docs/android/L4B-STATUS.md` §53。
- 欠账：rc 旁路非真实设备语义；suspend 实际功能未验证；原生库指令缺口持续存在。
- 证据补充：t4 `build/w53/run-t4.json`（cycles=11,999,885,448 / wall 825.9s /
  err=0），tee L2918–2931 SurfaceFlingerAIDL lazy-start 循环，`grep -c
  'PackageManager\|dexopt'`=0。
- 下一波：评估/实现最小 `SurfaceFlingerAIDL` stub（需 arm64 Android 交叉构建与
  binder parcel 交互），或提供 dummy HWC/Gralloc HAL 让 SF 存活注册；回归全套
  已通过，见 `build/w53/rc.txt`。
