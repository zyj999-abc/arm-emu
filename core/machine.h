/* machine.h — arm-emu 默认机器模型（L2 + M9 设备基础改造）
 *
 * 地址映射（波9 DEV-01/DEV-05：SP804 迁离 VIRT_MMIO 首槽）：
 *   0x0800_0000  GICD      (GICv2 distributor)
 *   0x0801_0000  GICC      (GICv2 CPU interface)
 *   0x0900_0000  PL011 UART0            (0x1000)  IRQ SPI1  = 33
 *   0x0A00_0000  VIRT_MMIO slot0..31    (每槽 0x200) IRQ SPI16+n（占位未实现）
 *   0x0A00_4000  SP804 定时器 0        (0x100)   IRQ SPI4  = 36
 *   0x0A00_4100  SP804 定时器 1        (0x100)   IRQ SPI5  = 37
 *   0x0A00_5000  framebuffer 寄存器窗   (0x40)    骨架（M9 无 IRQ 接线）
 *   0x4000_0000  DRAM 1GiB（默认，ARMEMU_DRAM_MB 驱动）
 *
 * 中断号（GIC 全局号 = 32 + SPI 号；DTB 里 hwirq 字段写 SPI 号）：
 *   UART0   = 33 (SPI 1)
 *   TIMER0  = 36 (SPI 4)
 *   TIMER1  = 37 (SPI 5)
 *   VIRTIO_NET     = 48 (SPI 16，slot0 @0x0A00_0000)
 *   VIRTIO_BLK     = 49 (SPI 17，slot1 @0x0A00_0200)
 *   VIRTIO_CONSOLE = 50 (SPI 18，slot2 @0x0A00_0400，占位未注册)
 *   VIRTIO_BLK2    = 51 (SPI 19，slot3 @0x0A00_0600，vendor/vdb)
 *   VIRTIO_BLK3    = 52 (SPI 20，slot4 @0x0A00_0800，userdata/vdc；波44，懒创建)
 *   FB              = 52 (SPI 20，预留未接线；与 blk3 不同时用)
 */
#ifndef ARM_EMU_MACHINE_H
#define ARM_EMU_MACHINE_H

#include "arm64.h"
#include "virtio.h"

typedef struct {
    uint64_t uart_base;
    uint64_t timer_base;      /* SP804 t0 基址（t1 = +0x100），默认 0x0A004000 */
    uint64_t gicd_base;
    uint64_t gicc_base;
    /* DEV-05 framebuffer：寄存器窗 + DRAM 扫描区（波9 骨架，guest 尚未驱动） */
    uint64_t fb_reg_base;     /* 默认 0x0A005000，窗口 0x40 */
    uint64_t fb_scan_base;    /* 默认 0x6F000000 */
    uint32_t fb_width, fb_height;  /* 默认 1280x720 XRGB8888 */
    /* 波10 virtio-net：槽0 transport @默认 0x0A00_0000（0x200），IRQ SPI16=48。
     * base==0 时取默认；virtio_net_off 非 0 显式禁用（仅测试隔离用）。 */
    uint64_t virtio_net_base;
    int      virtio_net_off;
    /* 波17 virtio-blk：槽1 transport @默认 0x0A00_0200（0x200），IRQ SPI17=49。
     * 镜像文件不在此结构（经 armemu_machine_blk_attach 绑定，避免 cfg 持有指针生命周期）。 */
    uint64_t virtio_blk_base;
    int      virtio_blk_off;
    /* 波22 第二 virtio-blk（vendor 分区，/dev/vdb）：槽3 transport
     * @默认 0x0A00_0600（0x200），IRQ SPI19=51。base==0 时取默认；
     * virtio_blk2_off 非 0 显式禁用（测试隔离用）。 */
    uint64_t virtio_blk2_base;
    int      virtio_blk2_off;
    /* 波44 第三 virtio-blk（userdata 分区，/dev/vdc）：槽4 transport
     * @默认 0x0A00_0800（0x200），IRQ SPI20=52。**懒创建**：machine_new
     * 不注册该槽，仅 armemu_machine_blk3_attach() 首次绑定镜像时创建，
     * 因此既有两盘配置（vda system + vdb vendor）的设备集与行为逐字节不变。 */
    uint64_t virtio_blk3_base;
    int      virtio_blk3_off;
} armemu_machine_cfg;

typedef struct armemu_machine armemu_machine;

enum {
    ARMEMU_IRQ_UART0         = 33,
    ARMEMU_IRQ_TIMER0        = 36,
    ARMEMU_IRQ_TIMER1        = 37,
    /* ARM generic timer PPIs：DT /timer PPI hwirq=14(phys)/11(virt)，
     * GIC 全局号 = 16 + PPI 号 → 30/27（波14 实测 ISENABLER0 bit30 被置） */
    ARMEMU_IRQ_ARCH_TIMER_PHYS = 30,
    ARMEMU_IRQ_ARCH_TIMER_VIRT = 27,
    ARMEMU_IRQ_VIRTIO_NET    = 48,   /* SPI16，DTB hwirq=16 */
    ARMEMU_IRQ_VIRTIO_BLK    = 49,   /* SPI17 */
    ARMEMU_IRQ_VIRTIO_CONSOLE= 50,   /* SPI18 */
    ARMEMU_IRQ_VIRTIO_BLK2   = 51,   /* SPI19，波22 vendor 盘 */
    ARMEMU_IRQ_VIRTIO_BLK3   = 52,   /* SPI20，波44 userdata 盘（懒创建） */
    ARMEMU_IRQ_FB            = 52,   /* SPI20，预留（未接线；不与 blk3 同时启用） */
};

armemu_machine *armemu_machine_new(emu64 *e, const armemu_machine_cfg *cfg);
armemu_machine *armemu_machine_default(emu64 *e);   /* 使用默认地址映射 */
void            armemu_machine_free(armemu_machine *m);

/* 推进一拍设备模型（timer/GIC/UART 中断电平汇总）：
 * 诊断探针链式挂 step hook 时复用，替代机器内部注册的 step hook */
void            armemu_machine_tick(armemu_machine *m);

/* 宿主 -> 客户机串口输入（注入一个字符到 RX FIFO） */
int  armemu_uart_putc(armemu_machine *m, char ch);

/* DEV-01/DEV-05 地址冲突自检：返回 0 表示当前 cfg 下所有 MMIO 区域
 * （UART/t0/t1/GICD/GICC/fb）两两不重叠，非 0 表示存在重叠。
 * 用于 make check 实证排除映射冲突（devices.md DR4）。 */
int  armemu_machine_map_ok(const armemu_machine *m);

/* 调试：读取内部状态，name 支持 t0.value/t0.control/t0.ris/t0.load、
 * gic.pending.N/gic.enable.N/gic.active.N/gic.ctlr/gic.pmr；成功返回 0 */
int  armemu_machine_dbg(armemu_machine *m, const char *name, uint64_t *out);

/* 波10：绑定/解绑 net 后端与 transport（后端创建后调用；测试也可用） */
void armemu_machine_net_attach(armemu_machine *m, virtio_net_backend *be);

/* 波17：为 virtio-blk 绑定宿主 raw image 后端；成功返回 0，失败 -1。
 * 设备本身在 machine_new 时创建（DTB 已声明该槽）。 */
int  armemu_machine_blk_attach(armemu_machine *m, const char *path);

/* 波22：为第二 virtio-blk（vdb）绑定宿主 raw image 后端；成功 0，失败 -1。 */
int  armemu_machine_blk2_attach(armemu_machine *m, const char *path);

/* 波44：为第三 virtio-blk（userdata/vdc，槽4 @0x0A00_0800）绑定宿主 raw
 * image 后端；首次调用时懒创建 transport（默认两盘配置下该设备不存在）。
 * 成功 0，失败 -1。 */
int  armemu_machine_blk3_attach(armemu_machine *m, const char *path);

#endif
