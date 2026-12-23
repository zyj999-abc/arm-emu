/* arm64.h — 从 0 自研 ARM64(AArch64) 解释执行内核对外 C ABI
 *
 * 分层定位：本文件属于「指令级仿真层」，是整个模拟器的最底层。
 * 上层（Go 设备模型 / Python 工具链）通过该 ABI 复用同一份内核，
 * 保证跨语言行为一致。
 *
 * v0.1 支持的指令子集见 docs/ARCHITECTURE.md。
 */
#ifndef ARM_EMU_ARM64_H
#define ARM_EMU_ARM64_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define ARMEMU_NREGS 31 /* X0..X30；X31 语义由指令决定（零寄存器/链接寄存器） */

typedef struct emu64 emu64;

/* semihosting 输出回调：客户机通过 SYS_WRITE0 打印字符串时触发 */
typedef void (*armemu_output_fn)(const char *text, void *user);

/* 构造/析构。mem_size 为平坦客户机内存大小（字节），2 的幂对齐由调用方保证。 */
emu64  *emu64_new(size_t mem_size);
void    emu64_free(emu64 *e);

/* 把原始机器码拷贝进客户机内存 addr 处，返回 0 成功，-1 越界。 */
int     emu64_load(emu64 *e, const uint8_t *code, size_t len, uint64_t addr);

uint8_t *emu64_mem(emu64 *e);                 /* 直接访问客户机内存（MMIO 预留用） */
size_t   emu64_memsize(const emu64 *e);

/* 运行直到 halt/异常或达到 max_insns。
 * 返回值：  0 = 正常结束（semihosting SYS_EXIT）
 *           1 = 达到 max_insns（时间片耗尽，可续跑）
 *          -1 = 执行异常（非法指令/取指越界等），详情见 errno-like last_error()
 */
int     emu64_run(emu64 *e, uint64_t entry, uint64_t max_insns);
int     emu64_last_error(const emu64 *e);      /* 最近一次错误码 */

uint64_t emu64_reg(const emu64 *e, int i);         /* X0..X30 */
void     emu64_set_reg(emu64 *e, int i, uint64_t v);
/* 波49：V0..V31 访问（低/高 64 位），用于 SIMD 指令差分对拍。 */
void     emu64_get_freg(const emu64 *e, int i, uint64_t out[2]);
void     emu64_set_freg(emu64 *e, int i, const uint64_t in[2]);
void     emu64_set_tpidr_el0(emu64 *e, uint64_t v);
uint64_t emu64_pc(const emu64 *e);
void     emu64_set_pc(emu64 *e, uint64_t pc);
uint64_t emu64_sp(const emu64 *e);
void     emu64_set_sp(emu64 *e, uint64_t sp);
uint32_t emu64_nzcv(const emu64 *e);              /* NZCV 标志 */

void    emu64_on_output(emu64 *e, armemu_output_fn cb, void *user);

/* ---- L2 设备模型配套 ---- */
typedef int (*armemu_mmio_rd_fn)(uint64_t offset, int bytes, uint64_t *val, void *user);
typedef int (*armemu_mmio_wr_fn)(uint64_t offset, int bytes, uint64_t val, void *user);

int     emu64_add_mmio(emu64 *e, uint64_t start, uint64_t end,
                        armemu_mmio_rd_fn rd, armemu_mmio_wr_fn wr, void *user);
int     emu64_raise_irq(emu64 *e);
int     emu64_raise_fiq(emu64 *e);
uint64_t emu64_cycles(const emu64 *e);
uint32_t emu64_daif(const emu64 *e);
/* 每执行一步后的回调（设备模型用来推进定时器、拉高中断线） */
void    emu64_set_step_hook(emu64 *e, void (*fn)(void *user), void *user);

/* 访存观测 hook（r18 诊断）：每次 mem_read/mem_write 翻译后回调，
 * walked=1 表示客户机页表遍历（mmu_walk）成功，0 表示 legacy 回落翻译 */
typedef void (*armemu_mem_hook_fn)(void *user, uint64_t va, uint64_t pa,
                                   int bytes, uint64_t val, int is_write,
                                   int walked);
void    emu64_set_mem_hook(emu64 *e, armemu_mem_hook_fn fn, void *user);

/* 诊断：按 mmu_walk 同路径 dump 某VA 的四级描述符（返回 mmu_walk 的结果码） */
int     armemu_dbg_walk_dump(emu64 *e, uint64_t va, uint64_t desc[4]);

/* ---- 波5：JIT 基础设施（默认关闭）----
 * 可执行代码缓冲区：W^X 安全两步——mmap RW 写入，seal 时 mprotect R|X。
 * 字节发射 API 供下一波块级 TCG 使用；运行期开关默认关闭，
 * 支持 ARMEMU_JIT 环境变量与 emu64_set_jit() 显式覆盖。 */
typedef struct armemu_codebuf armemu_codebuf;

int  armemu_codebuf_init(armemu_codebuf **out, size_t size);
void armemu_codebuf_free(armemu_codebuf *cb);
uint8_t *armemu_codebuf_base(armemu_codebuf *cb);
size_t   armemu_codebuf_size(armemu_codebuf *cb);
size_t   armemu_codebuf_offset(armemu_codebuf *cb);
int      armemu_codebuf_ok(armemu_codebuf *cb);       /* 无溢出/错误 */
int      armemu_codebuf_seal(armemu_codebuf *cb);     /* RW -> R|X，提交执行 */
int      armemu_codebuf_writable(armemu_codebuf *cb); /* seal 后不可写 */

void armemu_emit8(armemu_codebuf *cb, uint8_t b);
void armemu_emit16(armemu_codebuf *cb, uint16_t v);
void armemu_emit32(armemu_codebuf *cb, uint32_t v);
void armemu_emit64(armemu_codebuf *cb, uint64_t v);
void armemu_emit_bytes(armemu_codebuf *cb, const void *p, size_t n);
int  armemu_emit_align(armemu_codebuf *cb, unsigned align);

/* 运行时开关：默认关。env ARMEMU_JIT 非空且非 "0" 视为开启。 */
int  armemu_jit_env_enabled(void);
int  emu64_set_jit(emu64 *e, int on);
/* 波7a：JIT 是否发射 FP/NEON/CSEL helper（默认开；ARMEMU_JIT_FP=0 关闭，
 * 用于性能对照旧覆盖基线，解释器路径不受影响）。 */
int  armemu_jit_fp_env_enabled(void);
int  emu64_jit_enabled(const emu64 *e);

/* 解释器切换点：返回已翻译块的 host 入口；NULL 表示未命中 -> 解释器兜底。
 * key = (pc, el, daif, nzcv)，与 docs/design/jit.md 的 TB 特化一致。 */
void  *armemu_jit_lookup(emu64 *e, uint64_t pc, uint32_t el,
                         uint32_t daif, uint32_t nzcv);
void armemu_jit_stats(const emu64 *e, uint64_t *lookups,
                      uint64_t *hits, uint64_t *translations);
/* 波36：MMU 遍历/访存计数（仅 -DARMEMU_MMU_STATS 构建累加，默认全 0）。 */
void armemu_mmu_stats(const emu64 *e, uint64_t *walks, uint64_t *fetch_walks,
                      uint64_t *data_walks, uint64_t *walk_mem,
                      uint64_t *walk_faults, uint64_t *reads, uint64_t *writes);
uint64_t armemu_jit_flushes(const emu64 *e);
void armemu_tlb_stats(const emu64 *e, uint64_t *hits, uint64_t *misses,
                      uint64_t *epoch, uint32_t *pt_pages);

#if defined(__x86_64__)
/* 最小 x86_64 模板片段（波5 仅用于自检，不接入 guest 执行）：
 * mov eax, imm32; ret —— 证明代码缓冲区可执行、发射链可用。 */
void armemu_emit_x86_mov_eax_imm32(armemu_codebuf *cb, uint32_t imm);
void armemu_emit_x86_ret(armemu_codebuf *cb);
#endif

/* ---- 引导装载契约（全链路唯一来源）----
 * 约定：Image 装载地址 = ARMEMU_PHYS_BASE + Image 头 text_offset；
 * 测试内核的链接基址必须等于该值（tools/linkbin.py 从 Image 头自动推导）；
 * mkdtb 的 /memory size 必须为 ARMEMU_DRAM_SIZE，后备内存 memsz
 * 不得小于 ARMEMU_PHYS_BASE + ARMEMU_DRAM_SIZE（boot.c RAM 守卫依据）。
 * Makefile 可用 BOOT_PHYS_BASE / BOOT_MEM_MB 经 -D 覆盖，三处（C 编译、
 * linkbin --phys-base、mkdtb --mem-mb）由同一组变量驱动。 */
#ifndef ARMEMU_PHYS_BASE
#define ARMEMU_PHYS_BASE 0x40000000
#endif
#ifndef ARMEMU_DRAM_MB
#define ARMEMU_DRAM_MB 1024   /* 波9 DEV-03：64MiB → 1GiB（Android 下限） */
#endif
#define ARMEMU_DRAM_SIZE ((uint64_t)ARMEMU_DRAM_MB * 1024u * 1024u)
/* 后备内存（emu64_new 的 memsz）必须 ≥ PHYS_BASE + DRAM_SIZE，
 * 并另留 Image/DTB/initrd 余量（默认 64MiB）：memsz 默认 0x8400_0000。
 * backing 采用 mmap(MAP_NORESERVE) 惰性分配，未触碰页不占宿主 RSS。 */
#define ARMEMU_TEXT_OFFSET 0x80000

/* ---- L3 引导协议层（core/boot.c） ---- */
typedef struct {
    uint64_t text_offset;   /* Image 头 0x08：代码段相对 RAM 基址偏移（2M 对齐） */
    uint64_t image_size;    /* Image 头 0x10：镜像总大小 */
    uint64_t entry;         /* 装载后入口 = ARMEMU_PHYS_BASE + text_offset */
} armemu_image_info;

/* 解析 Image 头；成功返回 0，magic 不符/过小返回 -1 */
int     armemu_boot_parse_image(const uint8_t *img, size_t size, armemu_image_info *out);
/* 装载 Image + DTB 并设置启动状态（x0=DTB、EL2、DAIF 屏蔽）；
 * 成功返回 0 并把内核入口写入 *entry，失败返回 -1 */
int     armemu_boot_setup(emu64 *e, const uint8_t *img, size_t size,
                          const uint8_t *dtb, size_t dtb_size, uint64_t *entry);
/* r26：在 armemu_boot_setup 基础上装载 initramfs（放 DTB 后 2MB 对齐处）并
 * 回填 DTB /chosen 的 linux,initrd-start/end。initrd 为 NULL/0 时等价
 * armemu_boot_setup。失败返回 -1 */
int     armemu_boot_setup_initrd(emu64 *e, const uint8_t *img, size_t size,
                                 const uint8_t *dtb, size_t dtb_size,
                                 const uint8_t *initrd, size_t initrd_size,
                                 uint64_t *entry);
/* 解析 DTB /memory@* 节点声明的 DRAM 基址与大小（mkdtb 约定：reg=2×u64 BE）；
 * 找不到返回 -1。boot_setup 用它校验 guest RAM 不超出后备内存（r14 根因防护） */
int     armemu_dtb_ram_range(const uint8_t *dtb, size_t sz,
                             uint64_t *base, uint64_t *ramsize);
/* 波9 DEV-03：扫描全部 /memory@* 节点，返回最大顶地址 max(base+size)；
 * 无 memory 节点返回 -1。boot_setup 用它做多段内存守卫 */
int     armemu_dtb_ram_top(const uint8_t *dtb, size_t sz, uint64_t *top);

/* ---- 波11 L4b：Android boot/vendor_boot/init_boot 解析与装载 ----
 * 结构定义逐字段对齐 AOSP bootimg.h（packed），段偏移推导见 tools/android/bootimg.py。 */
#define ARMEMU_BOOT_ARGS_SIZE        512
#define ARMEMU_BOOT_EXTRA_ARGS_SIZE  1024
typedef struct {
    int      kind;          /* 0=boot, 1=vendor_boot, 2=init_boot */
    int      version;       /* header version */
    uint32_t page_size;     /* 段对齐粒度 */
    uint32_t kernel_size, ramdisk_size, dtb_size, bootconfig_size;
    size_t   kernel_off, ramdisk_off, dtb_off, bootconfig_off;
    uint64_t kernel_addr, ramdisk_addr, dtb_addr, tags_addr;
    uint32_t os_version;
    char     cmdline[ARMEMU_BOOT_ARGS_SIZE + ARMEMU_BOOT_EXTRA_ARGS_SIZE + 1];
} armemu_android_img;

#define ARMEMU_ANDROID_KIND_BOOT        0
#define ARMEMU_ANDROID_KIND_VENDOR_BOOT 1
#define ARMEMU_ANDROID_KIND_INIT_BOOT   2

/* 解析单个 Android 镜像头；kind_hint: -1=按 magic 自动，否则强制指定 kind。
 * 成功返回 0，失败返回 -1。 */
int     armemu_android_parse(const uint8_t *data, size_t size, int kind_hint,
                             armemu_android_img *out);
/* 按 Android 引导协议装载：boot 提供 GKI 内核（+ 可选 ramdisk），
 * vendor_boot 提供 vendor ramdisk + DTB + bootconfig，init_boot 提供 generic
 * ramdisk（Android 13+）。initramfs = vendor_ramdisk || generic_ramdisk ||
 * bootconfig trailer（不得在 vendor/generic 之间插页对齐空隙）。
 * dtb_fb 为 vendor_boot 无 DTB 时的兜底 DTB（可为 NULL）。失败返回 -1。 */
int     armemu_boot_android_setup(emu64 *e,
                                  const uint8_t *boot, size_t boot_sz,
                                  const uint8_t *vendor_boot, size_t vb_sz,
                                  const uint8_t *init_boot, size_t ib_sz,
                                  const uint8_t *dtb_fb, size_t dtb_fb_sz,
                                  uint64_t *entry);

/* ---- L4A-02 异常/调试注入骨架 ----
 * EL0 执行未实现编码时，内核在指令边界自动注入 EL1 同步 Undefined Instruction
 * 异常（EC=0x00, IL=1, ISS=指令编码），使真实 Linux 的 do_undefinstr /
 * send_sig(SIGILL) 路径可被触发；EL1 及更高 EL 仍保持「非法指令 = 停机」语义。
 *
 * ESR_ELx 字段布局：EC=bits[31:26]、IL=bit25、ISS=bits[24:0]（Linux esr.h：
 * ESR_ELx_EC_SHIFT=26/WIDTH=6、ESR_ELx_IL=1<<25）。向量偏移以 Linux
 * entry.S 为准：同步 0x400（低 EL AArch64）、异步 SError 0x580/0x380、
 * 当前 EL 同步 0x200。
 */
#define ARMEMU_EC_UNDEF        0x00u  /* Unknown reason / 未定义指令 */
#define ARMEMU_EC_SERROR       0x2Fu  /* System Error（异步外部中止） */
#define ARMEMU_EC_BREAKPT_LOW  0x30u  /* 断点异常，来自低 EL */
#define ARMEMU_EC_BREAKPT_CUR  0x31u  /* 断点异常，来自当前 EL */
#define ARMEMU_EC_SOFTSTP_LOW  0x32u  /* 单步异常，来自低 EL */
#define ARMEMU_EC_SOFTSTP_CUR  0x33u  /* 单步异常，来自当前 EL */
#define ARMEMU_EC_WATCHPT_LOW  0x34u  /* 观察点异常，来自低 EL */
#define ARMEMU_EC_WATCHPT_CUR  0x35u  /* 观察点异常，来自当前 EL */
#define ARMEMU_EC_BRK64        0x3Cu  /* AArch64 BRK 指令 */

/* SError pending：下个指令边界路由到 EL1（DAIF.A 未屏蔽时）。
 * iss 为 ESR ISS 字段（AET/SAS/SRT 等，默认 0）。 */
int emu64_raise_serror(emu64 *e);
int emu64_inject_serror(emu64 *e, uint32_t iss);

/* EL1 现场读取（异常向量 handler 可经 MRS 读到同址寄存器）。 */
uint64_t emu64_esr_el1(const emu64 *e);
uint64_t emu64_elr_el1(const emu64 *e);
uint64_t emu64_far_el1(const emu64 *e);
uint64_t emu64_spsr_el1(const emu64 *e);
/* 波25：PAR_EL1（AT 地址翻译结果，F=bit0/FST=bits[6:1]/PA=bits[47:12]）。 */
uint64_t emu64_par_el1(const emu64 *e);
uint32_t emu64_el(const emu64 *e);

/* Debug 注入最小骨架：kind 决定 EC（LOW/CUR 按来源 EL）。
 * 硬件断点匹配与单步计数不在本波范围（见 docs/research/exceptions-debug.md）。 */
#define ARMEMU_DBG_BREAKPOINT 1
#define ARMEMU_DBG_WATCHPOINT 2
#define ARMEMU_DBG_SOFTSTEP   3
int emu64_raise_debug(emu64 *e, int kind, uint32_t iss);
int     emu64_set_mdscr_el1(emu64 *e, uint64_t v);
uint64_t emu64_get_mdscr_el1(const emu64 *e);

void armemu_trace_every(emu64 *e, unsigned every); /* 每执行 every 步输出一行 PC（诊断用） */

/* ---- __bug_table（BUG/WARN 分流，r16） ----
 * arm64 内核的 WARN() 也编译为 brk #0x800 并在 __bug_table 留表项，
 * 语义为打印后继续执行；BUG() 则致命。模拟器在 boot 装载时扫描
 * Image 内嵌 __bug_table（12 字节表项：bug_addr_disp/file_disp/line/flags，
 * 地址为相对表项自身的符号位移，表尾以全零表项结束），brk 命中时查表分流。 */
#define ARMEMU_BUGFLAG_WARNING  0x1u
#define ARMEMU_BUGFLAG_ONCE     0x2u
#define ARMEMU_BUGFLAG_DONE     0x4u
#define ARMEMU_BUGFLAG_TAINT    0x8u

/* 扫描 Image 内嵌 __bug_table。命中时把各表项的 bug_addr 文件偏移与
 * flags 分别写入 off_out/flags_out（调用方提供 max_entries 容量的数组），
 * 返回表项数；未找到表返回 0，参数非法返回 -1。
 * 判据：连续 ≥32 个合法表项（位移指向镜像内的 brk #0x800、flags 值域合法）
 * 且表尾为全零表项。 */
int     armemu_bug_table_scan(const uint8_t *img, size_t size,
                              uint32_t *off_out, uint16_t *flags_out, int max_entries);

/* 向内核注入 bug 表（文件偏移 + flags 数组，n 为表项数）；内部拷贝。
 * 成功返回 0，参数非法返回 -1。boot_setup 扫描到表后经此装载；
 * 也供单测直接构造表项做双向行为验证。 */
int     emu64_set_bug_table(emu64 *e, const uint32_t *off, const uint16_t *flags, int n);

/* ---- 错误码 ---- */
enum {
    ARMEMU_OK = 0,
    ARMEMU_ERR_NONE         = 0,
    ARMEMU_ERR_ILLEGAL_INSN = 1,   /* 未实现/非法编码 */
    ARMEMU_ERR_FETCH_FAULT  = 2,   /* 取指越界 */
    ARMEMU_ERR_MEM_FAULT    = 3,   /* 数据访存越界 */
    ARMEMU_ERR_BAD_ARG      = 4
};

#ifdef __cplusplus
}
#endif
#endif /* ARM_EMU_ARM64_H */
