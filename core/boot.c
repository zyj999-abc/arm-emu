/* boot.c — L3.1 引导协议层
 *
 * 职责（对应 ARM64 Linux 启动协议）：
 *   1. 解析 Image 头（magic "ARM\x64"@0x38、text_offset@0x08、image_size@0x10）
 *   2. 按 text_offset 将 Image 装入客户机 RAM（当前平坦模型 RAM 基址 = 0）
 *   3. 放置 DTB 并设置启动寄存器：x0=DTB 物理地址，x1..x3=0
 *   4. 以 EL2、DAIF 全屏蔽状态启动内核（内核或测试内核自行完成 EL2→EL1 降落）
 */
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#include "arm64.h"
#include "arm64_internal.h"

#define ARM64_IMAGE_MAGIC   0x644D5241u   /* "ARM\x64" 小端 u32 */
#define ARMEMU_DTB_ALIGN    4096

/* 前向声明：Android 组合 initramfs 装载复用 /chosen 原地回填（定义在后） */
static int fdt_patch_chosen_u64(uint8_t *dtb, size_t dtb_size,
                                const char *name, uint64_t val);
/* DRAM 基址来自 arm64.h 的引导装载契约（ARMEMU_PHYS_BASE）：内核装载在
 * PHYS_BASE + text_offset；内核自建页表/线性映射的 __pa 计算依赖该基址
 * （曾因装载在 PA 0 致 TTBR1/init_pg_dir 指针整体偏低 0x40000000、
 * fixmap 遍历失败）。测试内核链接基址、DTB /memory size、后备 memsz
 * 均由同一组常量/构建变量驱动，见 Makefile BOOT_PHYS_BASE/BOOT_MEM_MB。 */

/* 从 FDT 结构块取大端 u32/u64 */
static uint32_t fdt_be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}
static uint64_t fdt_be64(const uint8_t *p) {
    return ((uint64_t)fdt_be32(p) << 32) | fdt_be32(p + 4);
}

/* dtb_ram_range — 解析 DTB 中 /memory@* 节点的 reg（mkdtb 约定：2×u64 BE），
 * 返回声明的 DRAM 基址与大小。找不到返回 -1。
 * 用途：boot_setup 启动前校验 guest RAM 声明不超过模拟器后备内存——
 * 若 DTB 声明的 RAM 顶超出 memsz，内核顶部分配的页（如 memblock 首页）
 * 第一次被访问即触发宿主侧 OOB 故障（r14 卡点根因）。 */
int armemu_dtb_ram_range(const uint8_t *dtb, size_t sz, uint64_t *base, uint64_t *ramsize) {
    if (!dtb || sz < 40 || fdt_be32(dtb) != 0xD00DFEEDu) return -1;
    uint32_t off_struct = fdt_be32(dtb + 12);
    uint32_t off_strings = fdt_be32(dtb + 16);
    if (off_struct >= sz || off_strings >= sz) return -1;
    size_t off = off_struct;
    int depth = 0, mem_stack[64];   /* 每层节点是否 memory 的精确栈
                                     * （旧实现用单个 in_memory 标志，离开 memory
                                     *  节点后残留 true，会把后续同名 reg 误算） */
    while (off + 4 <= sz) {
        uint32_t tok = fdt_be32(dtb + off); off += 4;
        if (tok == 1u) { /* FDT_BEGIN_NODE */
            size_t start = off;
            while (off < sz && dtb[off]) off++;
            off++; /* 跳过 NUL（FDT 要求名字后至少 1 字节） */
            off = (off + 3) & ~(size_t)3;
            int is_mem = (start + 6 <= sz) && dtb[start] == 'm' &&
                         strncmp((const char *)dtb + start, "memory", 6) == 0;
            if (depth < (int)(sizeof mem_stack / sizeof mem_stack[0]))
                mem_stack[depth] = is_mem;
            depth++;
        } else if (tok == 2u) { /* FDT_END_NODE */
            if (depth > 0) depth--;
        } else if (tok == 3u) { /* FDT_PROP */
            if (off + 8 > sz) return -1;
            uint32_t len = fdt_be32(dtb + off);
            uint32_t nameoff = fdt_be32(dtb + off + 4);
            off += 8;
            if (off + len > sz || nameoff >= off_strings || off_strings >= sz) return -1;
            const uint8_t *s = dtb + off_strings + nameoff;
            int in_mem = depth > 0 &&
                         depth <= (int)(sizeof mem_stack / sizeof mem_stack[0]) &&
                         mem_stack[depth - 1];
            if (in_mem && len == 16 && strncmp((const char *)s, "reg", 3) == 0) {
                *base = fdt_be64(dtb + off);
                *ramsize = fdt_be64(dtb + off + 8);
                return 0;
            }
            off = (off + len + 3) & ~(size_t)3;
        } else if (tok == 9u) { /* FDT_END */
            break;
        }
    }
    return -1;
}

/* armemu_dtb_ram_top — 波9 DEV-03：扫描 DTB 中全部 /memory@* 节点，
 * 返回所有声明区间的最大顶地址（max(base+size)）。多 memory 节点布局
 * （如未来 Cuttlefish 把 fb/CMA 拆出 /memory）下守卫仍须覆盖整个声明面。
 * 找不到任何 memory 节点返回 -1；top 通过出参返回。 */
int armemu_dtb_ram_top(const uint8_t *dtb, size_t sz, uint64_t *top) {
    if (!dtb || !top || sz < 40 || fdt_be32(dtb) != 0xD00DFEEDu) return -1;
    uint32_t off_struct = fdt_be32(dtb + 12);
    uint32_t off_strings = fdt_be32(dtb + 16);
    if (off_struct >= sz || off_strings >= sz) return -1;
    size_t off = off_struct;
    int depth = 0, mem_stack[64], found = 0;
    uint64_t best = 0;
    while (off + 4 <= sz) {
        uint32_t tok = fdt_be32(dtb + off); off += 4;
        if (tok == 1u) {
            size_t start = off;
            while (off < sz && dtb[off]) off++;
            off++;
            off = (off + 3) & ~(size_t)3;
            int is_mem = (start + 6 <= sz) && dtb[start] == 'm' &&
                         strncmp((const char *)dtb + start, "memory", 6) == 0;
            if (depth < (int)(sizeof mem_stack / sizeof mem_stack[0]))
                mem_stack[depth] = is_mem;
            depth++;
        } else if (tok == 2u) {
            if (depth > 0) depth--;
        } else if (tok == 3u) {
            if (off + 8 > sz) return -1;
            uint32_t len = fdt_be32(dtb + off);
            uint32_t nameoff = fdt_be32(dtb + off + 4);
            off += 8;
            if (off + len > sz || nameoff >= off_strings || off_strings >= sz) return -1;
            const uint8_t *s = dtb + off_strings + nameoff;
            int in_mem = depth > 0 &&
                         depth <= (int)(sizeof mem_stack / sizeof mem_stack[0]) &&
                         mem_stack[depth - 1];
            if (in_mem && len == 16 && strncmp((const char *)s, "reg", 3) == 0) {
                uint64_t b = fdt_be64(dtb + off);
                uint64_t n = fdt_be64(dtb + off + 8);
                if (b + n > best) best = b + n;
                found = 1;
            }
            off = (off + len + 3) & ~(size_t)3;
        } else if (tok == 9u) {
            break;
        }
    }
    if (!found) return -1;
    *top = best;
    return 0;
}

/* ---------- __bug_table 扫描（r16：BUG/WARN 分流） ----------
 * arm64 bug_entry（6.1 内核 arch/arm64/include/asm/bug.h）：
 *   signed int bug_addr_disp; signed int file_disp; unsigned short line; unsigned short flags;
 * 共 12 字节，4 字节对齐连续排列，表尾以全零表项结束。
 * bug_addr = 表项自身地址 + bug_addr_disp（相对位移）。arm64 上 BUG 与 WARN
 * 均编译为 brk #0x800（0xD4210000），语义靠 flags bit0（BUGFLAG_WARNING）区分。 */
#define ARM64_BRK_800   0xD4210000u   /* brk #0x800（BUG/WARN 陷阱） */
#define BUG_TABLE_MIN   32            /* 真实内核 bug 表远大于此（数百项） */
/* 波30：GKI 6.1 内核实测 __bug_table 有 11,965 项（本模拟器引导镜像
 * boot-cmdline.img 内嵌 Image，实测扫描），旧上限 4096 会截断后 2/3 表项，
 * 使第 6757 号等 WARN 落点查无表项 → 误判致命 BUG 停机（Android 107s
 * refcount WARN 触发，run err=1）。容量上限放宽到 65536。 */
#define BUG_TABLE_CAP   65536u

static uint32_t le32img(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint16_t le16img(const uint8_t *p) {
    return (uint16_t)(p[0] | (p[1] << 8));
}

/* 表项 off 处是否为合法 bug_entry：位移必须指向镜像内的 brk #0x800，
 * flags 值域受限（低 4 位为语义位；r19 实测内核 WARN 表项可含
 * BUGFLAG_TAINT(1<<8) 高位（如 0x0909），超 0xF 属合法——r16 的过严校验
 * 曾把真实 __bug_table 切成 <32 项的碎片致整表识别失败、全部 brk 误判致命） */
static int bug_entry_valid(const uint8_t *img, size_t size, size_t off) {
    if (off + 12 > size) return 0;
    int64_t disp = (int32_t)le32img(img + off);
    int64_t bug_off = (int64_t)off + disp;
    if (bug_off < 0 || bug_off + 4 > (int64_t)size) return 0;
    if (le32img(img + (size_t)bug_off) != ARM64_BRK_800) return 0;
    uint16_t flags = le16img(img + off + 10);
    if (flags > 0x0FFF) return 0;
    return 1;
}

int armemu_bug_table_scan(const uint8_t *img, size_t size,
                          uint32_t *off_out, uint16_t *flags_out, int max_entries) {
    if (!img || size < 12) return -1;
    size_t best = 0, best_n = 0;
    /* 表起始必 4 字节对齐；对每个候选起点求最长连续合法表项游程 */
    for (size_t s = 0; s + 12 <= size; s += 4) {
        if (!bug_entry_valid(img, size, s)) continue;
        size_t n = 0;
        while (s + (n + 1) * 12 <= size && bug_entry_valid(img, size, s + (n + 1) * 12)) n++;
        n++; /* 起点本身算一项 */
        if (n > best_n) { best_n = n; best = s; }
        if (best_n >= BUG_TABLE_CAP) break;
    }
    if (best_n < BUG_TABLE_MIN) return 0;
    /* 表尾必须是全零表项（结束标记），否则视为误判 */
    size_t end = best + best_n * 12;
    if (end + 12 > size) return 0;
    for (size_t i = 0; i < 12; i++)
        if (img[end + i]) return 0;

    /* 容量查询模式：调用方以 off_out==NULL（或 flags_out==NULL / 容量 0）
     * 先取真实表长，再按长度分配缓冲二次扫描（boot_place_kernel 用）。 */
    if (!off_out || !flags_out || max_entries <= 0)
        return (int)(best_n > 0x7FFFFFFFu ? 0x7FFFFFFFu : best_n);

    int n = 0;
    for (size_t i = 0; i < best_n && n < max_entries; i++, n++) {
        size_t ent = best + i * 12;
        /* � brk 落点地址（表项偏移 + bug_addr_disp），而非表项自身偏移——
         * bug_lookup 以陷阱处 pc 比对；r19 实测真实表项 disp≠0，r16 单测
         * disp=0 掩盖了此缺陷（致 WARN 全部误判致命 BUG 停机） */
        off_out[n]   = (uint32_t)((int64_t)ent + (int32_t)le32img(img + ent));
        flags_out[n] = le16img(img + ent + 10);
    }
    return n;
}

int armemu_boot_parse_image(const uint8_t *img, size_t size, armemu_image_info *out) {
    if (!img || !out) return -1;
    /* 头字段至少需要到 0x38+4 */
    if (size < 0x40) return -1;
    uint32_t magic = 0;
    for (int i = 0; i < 4; i++) magic |= (uint32_t)img[0x38 + i] << (8 * i);
    if (magic != ARM64_IMAGE_MAGIC) return -1;
    uint64_t text_offset = 0, image_size = 0;
    for (int i = 0; i < 8; i++) {
        text_offset |= (uint64_t)img[0x08 + i] << (8 * i);
        image_size  |= (uint64_t)img[0x10 + i] << (8 * i);
    }
    out->text_offset = text_offset;
    out->image_size  = image_size ? image_size : size;
    out->entry       = ARMEMU_PHYS_BASE + text_offset;   /* 装载在 DRAM 基址 */
    return 0;
}

/* 成功返回 0 并把内核入口写入 *entry；失败返回 -1 */
static int boot_place_kernel(emu64 *e, const uint8_t *img, size_t size,
                             const uint8_t *dtb, size_t dtb_size, uint64_t *entry) {
    if (!e || !img || !dtb || !entry) return -1;
    armemu_image_info info;
    if (armemu_boot_parse_image(img, size, &info) != 0) return -1;

    /* guest RAM 声明必须落在后备内存内：DTB 声明的 RAM 顶超出 memsz 时，
     * 内核顶部分配的页（memblock 首页等）首次访问即宿主 OOB（r14 根因）。
     * 波9：多 memory 节点取所有节点最大顶地址。 */
    {
        uint64_t ram_top = 0;
        if (armemu_dtb_ram_top(dtb, dtb_size, &ram_top) == 0 &&
            ram_top > e->memsz)
            return -1;
    }

    /* EFI stub 变体：code0 高 16 位为 "MZ"，code1 是跳往真实 stext 的 B 指令 */
    uint32_t code0 = 0, code1 = 0;
    for (int i = 0; i < 4; i++) {
        code0 |= (uint32_t)img[i] << (8 * i);
        code1 |= (uint32_t)img[4 + i] << (8 * i);
    }
    /* MZ 位于 code0 低 16 位（'M'@0x0,'Z'@0x1）；code1 是跳往真实 stext 的 B 指令 */
    if ((code0 & 0xFFFF) == 0x5A4D && (code1 >> 26) == 5 /* B */) {
        int64_t off = code1 & 0x3FFFFFF;
        if (off & 0x2000000) off -= 0x4000000;
        info.entry += (uint64_t)(off * 4) + 4;
    }

    /* Image 装载到 DRAM 基址 + text_offset */
    if (ARMEMU_PHYS_BASE + info.text_offset + size > e->memsz) return -1;
    memcpy(e->mem + ARMEMU_PHYS_BASE + info.text_offset, img, size);

    /* 扫描 Image 内嵌 __bug_table 并装载（brk #0x800 分流用，r16）。
     * 表项位移按装载后的文件偏移存放；查表时同时尝试内核 VA 形式
     * （0xffff800008000000+off）与 PA 形式（0x40000000+off）的 pc。
     * 波30：先查询真实表长再分配，避免固定 4096 上限截断 GKI 的 ~1.2 万项
     * WARN 表（截断后 WARN 落点查无表项会被误判致命 BUG）。 */
    {
        int nb = armemu_bug_table_scan(img, size, NULL, NULL, 0);
        if (nb < 0) nb = 0;
        if (nb > 0) {
            uint32_t *offs = (uint32_t *)malloc((size_t)nb * sizeof(uint32_t));
            uint16_t *flags = (uint16_t *)malloc((size_t)nb * sizeof(uint16_t));
            int got = -1;
            if (offs && flags)
                got = armemu_bug_table_scan(img, size, offs, flags, nb);
            if (got > 0)
                emu64_set_bug_table(e, offs, flags, got);
            free(offs);
            free(flags);
        }
    }

    /* DTB 放在内核真实内存占用之后留足余量。r18 实测：Image 文件尾 ==
     * __kvm_nvhe_cur（nVHE BSS 起始），__primary_switched 清 nVHE BSS 会把
     * 按文件尾放置的 DTB 清零 → fixmap_remap_fdt 报 invalid DTB。
     * image_size（Image 头 0x10）覆盖内核全footprint，另留 16MB 防御后续段。 */
    uint64_t dtb_addr = ((ARMEMU_PHYS_BASE + info.text_offset + info.image_size
                          + 0x1000000ull)
                         & ~(uint64_t)(ARMEMU_DTB_ALIGN - 1));
    if (dtb_addr + dtb_size > e->memsz) return -1;
    memcpy(e->mem + dtb_addr, dtb, dtb_size);

    /* 启动寄存器：x0=DTB，x1..x3=0 */
    e->x[0] = dtb_addr;
    e->x[1] = 0;
    e->x[2] = 0;
    e->x[3] = 0;

    /* 从 EL2 启动，中断/调试异常全屏蔽（内核期望的干净状态） */
    e->el = 2;
    e->sp[2] = e->memsz;
    e->daif = 0xF;
    e->nzcv = 0;
    *entry = info.entry;
    return 0;
}

int armemu_boot_setup(emu64 *e, const uint8_t *img, size_t size,
                      const uint8_t *dtb, size_t dtb_size, uint64_t *entry) {
    return boot_place_kernel(e, img, size, dtb, dtb_size, entry);
}

/* ---- 指令级 trace（诊断用）：每 every 步经输出回调打印 PC ---- */
static struct {
    emu64 *e;
    unsigned every;
    uint64_t n;
    armemu_output_fn cb;
    void *ud;
} g_trace;

static void boot_trace_hook(void *user) {
    (void)user;
    if (++g_trace.n % g_trace.every == 0 && g_trace.cb) {
        char buf[64];
        int n = snprintf(buf, sizeof buf, "[trace %llu] pc=0x%llx\n",
                         (unsigned long long)g_trace.n, (unsigned long long)g_trace.e->pc);
        if (n > 0) g_trace.cb(buf, g_trace.ud);
    }
}

void armemu_trace_every(emu64 *e, unsigned every) {
    g_trace.e = e;
    g_trace.every = every ? every : 1;
    g_trace.n = 0;
    g_trace.cb = e->out_cb;
    g_trace.ud = e->out_user;
    emu64_set_step_hook(e, boot_trace_hook, e);
}

/* ---------- initrd 装载（r26：L3 收尾——VFS mount root panic 闭环） ----------
 * 内核在 PCI quirks 后一路推进至 VFS 挂载根文件系统，因无 rootfs panic
 * （diag_r26e 实测 fmt="VFS: Unable to mount root fs on %s"，panic 的
 * mdelay 自旋循环是此前三次长跑停点的真正原因）。本函数在
 * armemu_boot_setup 之后装载 initramfs 并回填 DTB /chosen 的
 * linux,initrd-start/end（u64 BE，值需运行期确定故原地补丁）。 */
static int fdt_patch_chosen_u64(uint8_t *dtb, size_t dtb_size,
                                const char *name, uint64_t val) {
    if (dtb_size < 40 + 16) return -1;
    uint32_t struct_off = fdt_be32(dtb + 8);
    uint32_t strings_off = fdt_be32(dtb + 12);   /* header: off_dt_strings@12（+16 是 off_mem_rsvmap） */
    uint32_t struct_size = fdt_be32(dtb + 36);   /* header: size_dt_struct@36（+32 是 size_dt_strings） */
    size_t nlen = strlen(name);
    uint32_t off = struct_off, end = struct_off + struct_size;
    while (off + 4 <= end && off + 4 <= dtb_size) {
        uint32_t tok = fdt_be32(dtb + off);
        off += 4;
        if (tok == 9 /* FDT_END */) break;
        if (tok == 1 /* FDT_BEGIN_NODE */) {
            /* 跳过节点名（NUL 结尾 + 4 字节补齐） */
            uint32_t p = off;
            while (p < end && p < dtb_size && dtb[p] != 0) p++;
            off = (p + 4) & ~(uint32_t)3;
            continue;
        }
        if (tok == 2 /* FDT_END_NODE */) continue;
        if (tok == 3 /* FDT_PROP */) {
            if (off + 8 > dtb_size) return -1;
            uint32_t vlen = fdt_be32(dtb + off);
            uint32_t nameoff = fdt_be32(dtb + off + 4);
            const char *s = (const char *)dtb + strings_off + nameoff;
            if (vlen == 8 && strncmp(s, name, nlen) == 0 && s[nlen] == 0) {
                dtb[off + 8 + 0] = (uint8_t)(val >> 56);
                dtb[off + 8 + 1] = (uint8_t)(val >> 48);
                dtb[off + 8 + 2] = (uint8_t)(val >> 40);
                dtb[off + 8 + 3] = (uint8_t)(val >> 32);
                dtb[off + 8 + 4] = (uint8_t)(val >> 24);
                dtb[off + 8 + 5] = (uint8_t)(val >> 16);
                dtb[off + 8 + 6] = (uint8_t)(val >> 8);
                dtb[off + 8 + 7] = (uint8_t)val;
                return 0;
            }
            /* PROP：4 + 8 + vlen + pad4 */
            off += 8 + vlen;
            off = (off + 3) & ~(uint32_t)3;
        }
    }
    return -1;
}

/* initrd 放 DTB 之后 2MB 对齐处并回填 /chosen；返回 0 成功。 */
static int boot_place_initrd(emu64 *e, const uint8_t *initrd, size_t initrd_size,
                             size_t dtb_size) {
    if (!initrd || !initrd_size) return 0;
    uint64_t dtb_addr = e->x[0];
    uint64_t initrd_addr = (dtb_addr + dtb_size + 0x1FFFFFull) & ~0x1FFFFFull;
    if (initrd_addr + initrd_size > e->memsz) return -1;
    memcpy(e->mem + initrd_addr, initrd, initrd_size);
    if (fdt_patch_chosen_u64(e->mem + dtb_addr, dtb_size,
                             "linux,initrd-start", initrd_addr) != 0) return -1;
    if (fdt_patch_chosen_u64(e->mem + dtb_addr, dtb_size,
                             "linux,initrd-end", initrd_addr + initrd_size) != 0) return -1;
    return 0;
}

int armemu_boot_setup_initrd(emu64 *e, const uint8_t *img, size_t size,
                             const uint8_t *dtb, size_t dtb_size,
                             const uint8_t *initrd, size_t initrd_size,
                             uint64_t *entry) {
    if (armemu_boot_setup(e, img, size, dtb, dtb_size, entry) != 0) return -1;
    return boot_place_initrd(e, initrd, initrd_size, dtb_size);
}


/* ============================================================================
 * 波11 L4b：Android boot/vendor_boot/init_boot 解析与装载
 *
 * 结构定义（packed）逐字段对齐 AOSP bootimg.h；同一套偏移推导见
 * tools/android/bootimg.py（Python 侧 selftest 双向覆盖）。
 *   boot v3/v4:      [header 4096][kernel][ramdisk][signature(v4)]
 *   init_boot v4:    [header 4096][ramdisk]      （复用 boot v4 头布局）
 *   vendor_boot v3:  [header page][vendor_ramdisk][dtb]
 *   vendor_boot v4:  [header page][vendor_ramdisk][dtb][vnd table][bootconfig]
 * bootconfig footer（Linux include/linux/bootconfig.h）：
 *   [text][padding][size le32][checksum le32]["#BOOTCONFIG\n"]
 *   checksum = text 逐字节求和（padding 前计算），size 含 padding。
 * ==========================================================================*/
#define ANDRV_BOOT_MAGIC        "ANDROID!"
#define ANDRV_VENDOR_MAGIC      "VNDRBOOT"
#define ANDRV_BOOTCONFIG_MAGIC  "#BOOTCONFIG\n"
#define ANDRV_BOOTCONFIG_MAGIC_LEN 12u
#define ANDRV_VNDR_HDR_V3_SIZE  2112u
#define ANDRV_VNDR_HDR_V4_SIZE  2128u

static uint32_t le32at(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint64_t le64at(const uint8_t *p) {
    return ((uint64_t)le32at(p) << 32) | le32at(p + 4);
}
static uint32_t al4k(uint64_t n, uint32_t a) {
    return (uint32_t)((n + a - 1) / a * a);
}
static void cp_str(char *dst, size_t cap, const uint8_t *src, size_t n) {
    size_t i;
    for (i = 0; i < n && i + 1 < cap; i++) {
        dst[i] = (char)src[i];
        if (!src[i]) return;
    }
    dst[i < cap ? i : cap - 1] = 0;
}

/* kind_hint: -1 自动，0/1/2 强制 */
int armemu_android_parse(const uint8_t *data, size_t size, int kind_hint,
                         armemu_android_img *out) {
    if (!data || !out || size < 8) return -1;
    int is_vendor = (memcmp(data, ANDRV_VENDOR_MAGIC, 8) == 0);
    int is_boot = (memcmp(data, ANDRV_BOOT_MAGIC, 8) == 0);
    if (!is_vendor && !is_boot) return -1;
    int kind = is_vendor ? ARMEMU_ANDROID_KIND_VENDOR_BOOT
                         : ARMEMU_ANDROID_KIND_BOOT;
    if (kind_hint >= 0) {
        if (kind_hint == ARMEMU_ANDROID_KIND_VENDOR_BOOT && !is_vendor) return -1;
        if (kind_hint != ARMEMU_ANDROID_KIND_VENDOR_BOOT && is_vendor) return -1;
        kind = kind_hint;
    }
    memset(out, 0, sizeof *out);
    out->kind = kind;

    if (kind == ARMEMU_ANDROID_KIND_VENDOR_BOOT) {
        if (size < ANDRV_VNDR_HDR_V3_SIZE) return -1;
        uint32_t ver = le32at(data + 0x08);
        if (ver != 3 && ver != 4) return -1;
        out->version = (int)ver;
        out->page_size = le32at(data + 0x0C) ? le32at(data + 0x0C) : 4096;
        out->kernel_addr = le32at(data + 0x10);
        out->ramdisk_addr = le32at(data + 0x14);
        out->ramdisk_size = le32at(data + 0x18);
        out->tags_addr = le32at(data + 0x81C);
        out->dtb_size = le32at(data + 0x834);
        out->dtb_addr = le64at(data + 0x838);
        cp_str(out->cmdline, sizeof out->cmdline, data + 0x1C, 2048);
        uint32_t hdr_sz = (ver == 3) ? ANDRV_VNDR_HDR_V3_SIZE : ANDRV_VNDR_HDR_V4_SIZE;
        uint32_t hdr_space = al4k(hdr_sz, out->page_size);
        out->ramdisk_off = hdr_space;
        uint64_t off = (uint64_t)al4k((uint64_t)hdr_space + out->ramdisk_size,
                                      out->page_size);
        out->dtb_off = off;
        off = (uint64_t)al4k(off + out->dtb_size, out->page_size);
        if (ver == 4) {
            uint32_t table_size = le32at(data + 0x840);
            out->bootconfig_size = le32at(data + 0x84C);
            /* bootconfig 段紧随 vendor ramdisk table */
            off = (uint64_t)al4k(off + table_size, out->page_size);
            out->bootconfig_off = off;
        }
        /* 段边界守卫 */
        if (out->ramdisk_off + out->ramdisk_size > size) return -1;
        if (out->dtb_off + out->dtb_size > size) return -1;
        if (out->bootconfig_off + out->bootconfig_size > size) return -1;
        return 0;
    }

    /* boot / init_boot（magic ANDROID!） */
    uint32_t ver = le32at(data + 0x28);
    if ((ver == 3 || ver == 4) && size >= 0x630) {
        out->version = (int)ver;
        out->page_size = 4096;
        out->kernel_size = le32at(data + 0x08);
        out->ramdisk_size = le32at(data + 0x0C);
        out->os_version = le32at(data + 0x10);
        cp_str(out->cmdline, sizeof out->cmdline, data + 0x2C, 1536);
        out->kernel_off = 4096;
        uint64_t off = (uint64_t)al4k(4096 + out->kernel_size, 4096);
        out->ramdisk_off = off;
        off = (uint64_t)al4k(off + out->ramdisk_size, 4096);
        if (kind == ARMEMU_ANDROID_KIND_INIT_BOOT && out->kernel_size) return -1;
        if (out->kernel_off + out->kernel_size > size) return -1;
        if (out->ramdisk_off + out->ramdisk_size > size) return -1;
        return 0;
    }

    /* v0/v1/v2：仅解析常用字段与 kernel/ramdisk 偏移 */
    if (size < 0x65C) return -1;
    out->version = (int)ver;
    out->page_size = le32at(data + 0x24) ? le32at(data + 0x24) : 4096;
    out->kernel_size = le32at(data + 0x08);
    out->kernel_addr = le32at(data + 0x0C);
    out->ramdisk_size = le32at(data + 0x10);
    out->ramdisk_addr = le32at(data + 0x14);
    out->os_version = le32at(data + 0x28);
    cp_str(out->cmdline, sizeof out->cmdline, data + 0x3C, 512);
    out->kernel_off = al4k(out->page_size, out->page_size);
    uint64_t off = (uint64_t)al4k(out->kernel_off + out->kernel_size, out->page_size);
    out->ramdisk_off = off;
    if (out->kernel_off + out->kernel_size > size) return -1;
    if (out->ramdisk_off + out->ramdisk_size > size) return -1;
    return 0;
}

/* bootconfig footer 追加：dst 须预置 text（可不含结尾 NUL）；返回追加后总长。 */
static size_t boot_append_bootconfig(uint8_t *dst, size_t cur_len,
                                     const uint8_t *text, size_t text_len) {
    size_t i, n = text_len;
    memcpy(dst + cur_len, text, text_len);
    if (n == 0 || text[text_len - 1] != 0) {
        dst[cur_len + n] = 0;   /* 调用方保证 dst 有 +1 余量 */
        n++;
    }
    uint32_t sum = 0;
    for (i = 0; i < n; i++) sum += dst[cur_len + i];
    size_t total = cur_len + n + ANDRV_BOOTCONFIG_MAGIC_LEN + 8;
    size_t pad = (4 - (total & 3)) & 3;
    memset(dst + cur_len + n, 0, pad);
    size_t size_field = n + pad;
    uint8_t *f = dst + cur_len + size_field;
    f[0] = (uint8_t)(size_field); f[1] = (uint8_t)(size_field >> 8);
    f[2] = (uint8_t)(size_field >> 16); f[3] = (uint8_t)(size_field >> 24);
    f[4] = (uint8_t)sum; f[5] = (uint8_t)(sum >> 8);
    f[6] = (uint8_t)(sum >> 16); f[7] = (uint8_t)(sum >> 24);
    memcpy(f + 8, ANDRV_BOOTCONFIG_MAGIC, ANDRV_BOOTCONFIG_MAGIC_LEN);
    return cur_len + size_field + ANDRV_BOOTCONFIG_MAGIC_LEN + 8;
}

int armemu_boot_android_setup(emu64 *e,
                              const uint8_t *boot, size_t boot_sz,
                              const uint8_t *vendor_boot, size_t vb_sz,
                              const uint8_t *init_boot, size_t ib_sz,
                              const uint8_t *dtb_fb, size_t dtb_fb_sz,
                              uint64_t *entry) {
    if (!e || !boot || !boot_sz || !entry) return -1;
    armemu_android_img bi, vi, ini;
    memset(&vi, 0, sizeof vi);
    memset(&ini, 0, sizeof ini);
    if (armemu_android_parse(boot, boot_sz, ARMEMU_ANDROID_KIND_BOOT, &bi) != 0)
        return -1;
    if (vendor_boot && vb_sz &&
        armemu_android_parse(vendor_boot, vb_sz,
                             ARMEMU_ANDROID_KIND_VENDOR_BOOT, &vi) != 0)
        return -1;
    if (init_boot && ib_sz &&
        armemu_android_parse(init_boot, ib_sz,
                             ARMEMU_ANDROID_KIND_INIT_BOOT, &ini) != 0)
        return -1;
    if (bi.kernel_size == 0) return -1;

    /* DTB：优先 vendor_boot，其次 boot v2 自带，最后兜底参数 */
    const uint8_t *dtb = NULL;
    size_t dtb_sz = 0;
    if (vi.dtb_size) {
        dtb = vendor_boot + vi.dtb_off;
        dtb_sz = vi.dtb_size;
    } else if (bi.dtb_size) {
        dtb = boot + bi.dtb_off;
        dtb_sz = bi.dtb_size;
    } else if (dtb_fb && dtb_fb_sz) {
        dtb = dtb_fb;
        dtb_sz = dtb_fb_sz;
    } else {
        return -1;
    }

    /* 组合 initramfs：vendor_ramdisk || generic_ramdisk || bootconfig trailer */
    const uint8_t *generic = NULL;
    size_t generic_sz = 0;
    if (bi.ramdisk_size) {
        generic = boot + bi.ramdisk_off;
        generic_sz = bi.ramdisk_size;
    } else if (ini.ramdisk_size) {
        generic = init_boot + ini.ramdisk_off;
        generic_sz = ini.ramdisk_size;
    }
    size_t body = (size_t)vi.ramdisk_size + generic_sz;
    /* +1 余量用于补 bootconfig 结尾 NUL */
    size_t cap = body + vi.bootconfig_size + 8 + 16;
    uint8_t *ramdisk = (uint8_t *)malloc(cap ? cap : 1);
    if (!ramdisk) return -1;
    size_t cur = 0;
    if (vi.ramdisk_size) {
        memcpy(ramdisk, vendor_boot + vi.ramdisk_off, vi.ramdisk_size);
        cur = vi.ramdisk_size;
    }
    if (generic_sz) {
        memcpy(ramdisk + cur, generic, generic_sz);
        cur += generic_sz;
    }
    if (vi.bootconfig_size) {
        cur = boot_append_bootconfig(ramdisk, cur,
                                     vendor_boot + vi.bootconfig_off,
                                     vi.bootconfig_size);
    }

    int rc = boot_place_kernel(e, boot + bi.kernel_off, bi.kernel_size,
                               dtb, dtb_sz, entry);
    if (rc == 0)
        rc = boot_place_initrd(e, ramdisk, cur, dtb_sz);
    free(ramdisk);
    return rc;
}
