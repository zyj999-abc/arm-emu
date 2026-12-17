/* virtio.h — virtio-mmio modern(v2) transport（波10 net；波17 增 blk）
 *
 * 范围（docs/design/devices.md §2）：
 *  - 每槽 0x200 MMIO 寄存器窗：Magic/Version/DeviceID/VendorID、
 *    DeviceFeatures(Sel)/DriverFeatures(Sel)、QueueSel/NumMax/Num/Ready、
 *    Desc/Avail/Used 64 位 GPA、QueueNotify、InterruptStatus/ACK、Status、
 *    ConfigGeneration、Config 空间（net: MAC[6]+Status[2]；blk: capacity/
 *    size_max/seg_max/blk_size…）。
 *  - virtqueue：net RX(0)/TX(1) 双队列、blk 单请求队列；描述符链拼接
 *    （VIRTIO_F_VERSION_1，不 advertise INDIRECT/MRG_RXBUF/CSUM/GSO），
 *    used ring 回写 + IRQ 注入。
 *  - console 槽仍仅 DTB 声明（未注册 MMIO）。
 */
#ifndef ARM_EMU_VIRTIO_H
#define ARM_EMU_VIRTIO_H

#include <stddef.h>
#include <stdint.h>

#include "arm64.h"

/* ---- virtio-mmio modern 寄存器偏移（QEMU/Linux virtio_mmio 布局）---- */
#define VM_REG_MAGIC_VALUE        0x000
#define VM_REG_VERSION            0x004
#define VM_REG_DEVICE_ID          0x008
#define VM_REG_VENDOR_ID          0x00C
#define VM_REG_DEVICE_FEATURES    0x010
#define VM_REG_DEVICE_FEATURES_SEL 0x014
#define VM_REG_DRIVER_FEATURES    0x020
#define VM_REG_DRIVER_FEATURES_SEL 0x024
#define VM_REG_QUEUE_SEL          0x030
#define VM_REG_QUEUE_NUM_MAX      0x034
#define VM_REG_QUEUE_NUM          0x038
#define VM_REG_QUEUE_READY        0x044
#define VM_REG_QUEUE_NOTIFY       0x050
#define VM_REG_INTERRUPT_STATUS   0x060
#define VM_REG_INTERRUPT_ACK      0x064
#define VM_REG_STATUS             0x070
#define VM_REG_QUEUE_DESC_LOW     0x080
#define VM_REG_QUEUE_DESC_HIGH    0x084
#define VM_REG_QUEUE_AVAIL_LOW    0x090
#define VM_REG_QUEUE_AVAIL_HIGH   0x094
#define VM_REG_QUEUE_USED_LOW     0x0A0
#define VM_REG_QUEUE_USED_HIGH    0x0A4
#define VM_REG_CONFIG_GENERATION  0x0FC
#define VM_REG_CONFIG             0x100

#define VM_MAGIC_VALUE            0x74726976u  /* "virt" */
#define VM_VERSION_MODERN         2u
#define VM_DEVICE_ID_NET          1u
#define VM_DEVICE_ID_BLK          2u        /* VIRTIO_ID_BLOCK */
#define VM_VENDOR_ID_QEMU         0x554D4551u /* "QEMU" */

/* config 空间上限（blk config 用 32B，见 virtio_blk_config 布局） */
#define VM_CONFIG_MAX             64

/* virtio 1.0 status bits（OASISvirtio 1.3 §2.2 / Linux virtio_config.h）*/
#define VM_STATUS_ACKNOWLEDGE     0x01u
#define VM_STATUS_DRIVER          0x02u
#define VM_STATUS_FAILED          0x80u
#define VM_STATUS_FEATURES_OK     0x08u
#define VM_STATUS_DRIVER_OK       0x04u
#define VM_STATUS_DEVICE_NEEDS_RESET 0x40u

/* InterruptStatus 位 */
#define VM_ISR_USED_RING          0x01u
#define VM_ISR_CONFIG             0x02u

/* virtio-net feature bits（本设备 advertise 的最小子集）
 * 事实：VIRTIO_NET_F_CSUM=0、VIRTIO_NET_F_MAC=5、VIRTIO_NET_F_STATUS=16
 * （include/uapi/linux/virtio_net.h；devices.md §2.2 原写 MAC=bit0 有误，波10 实测纠正） */
#define VNET_F_MAC                5u          /* bit5 */
#define VNET_F_STATUS             16u         /* bit16 */
#define VIRTIO_F_VERSION_1        32u         /* bit32（modern 必需，Linux virtio_features_ok）*/

#define VNET_MAC_LEN              6
#define VNET_STATUS_LEN           2
#define VNET_CONFIG_LEN           (VNET_MAC_LEN + VNET_STATUS_LEN)

/* TX/RX 净荷前缀长度：VIRTIO_F_VERSION_1 下 Linux virtio_net 使用
 * struct virtio_net_hdr_v1（12B，含 num_buffers）；legacy 才是 10B。
 * 波10 实测反汇编 virtnet_probe：features & (VERSION_1/MRG/offloads) → 12。 */
#define VNET_HDR_LEN              12

/* virtqueue 常量 */
#define VNET_NUM_QUEUES           2           /* 0=RX, 1=TX */
#define VNET_QUEUE_NUM_MAX        256
#define VNET_MAX_FRAME            65536       /* 拼接缓冲上限 */
#define VNET_RX_PENDING_MAX       8           /* 后端已收、待投 guest 缓冲的帧上限 */

/* ---- virtio-blk feature bits（include/uapi/linux/virtio_blk.h）---- */
#define VBLK_F_SEG_MAX            2u          /* bit2：每请求最大段数 */
#define VBLK_F_BLK_SIZE           6u          /* bit6：可配置逻辑块大小 */
#define VBLK_F_FLUSH              9u          /* bit9：REQ_FLUSH 支持 */

/* 请求类型 */
#define VBLK_T_IN                 0u
#define VBLK_T_OUT                1u
#define VBLK_T_FLUSH              4u
/* 完成状态 */
#define VBLK_S_OK                 0u
#define VBLK_S_IOERR              1u
#define VBLK_S_UNSUPP             2u

#define VBLK_NUM_QUEUES           1           /* 单请求队列（queue 0） */
#define VBLK_QUEUE_NUM_MAX        256
#define VBLK_SECTOR_SZ            512u        /* capacity/sector 单位 */
#define VBLK_MAX_DATA             (8u << 20)  /* 单请求数据上限 8MiB */
#define VBLK_MAX_CHAIN            256         /* 描述符链上限 */
#define VBLK_CONFIG_LEN           32          /* virtio_blk_config 有效字段 */

typedef struct virtio_mmio virtio_mmio;
typedef struct virtio_net_backend virtio_net_backend;

/* 中断线回调：level=1 拉高 GIC pending，0 撤销（由 machine.c 接 gic） */
typedef void (*virtio_irq_fn)(void *user, int irq, int level);

/* 创建 net transport；irq_user/irq_fn 可为 NULL（NULL 时只记 ISR 不接线）。
 * base 为槽基址（默认 0x0A00_0000），size 固定 0x200。 */
virtio_mmio *virtio_mmio_net_new(emu64 *e, uint64_t base, int irq,
                                 virtio_irq_fn irq_fn, void *irq_user);

/* 创建 blk transport（槽1 @0x0A00_0200, IRQ49）。path 可为 NULL：
 * NULL 表示无宿主磁盘后端（capacity=0，请求返回 IOERR）；非 NULL 时打开
 * raw image 作为磁盘（O_RDWR，失败回退 O_RDONLY），capacity=文件大小/512。 */
virtio_mmio *virtio_mmio_blk_new(emu64 *e, uint64_t base, int irq,
                                 virtio_irq_fn irq_fn, void *irq_user,
                                 const char *path);

/* 绑定/更换宿主文件镜像后端；成功返回 0，失败 -1（fd 不变或关闭旧 fd）。
 * 使用 pread/pwrite 定位读写（线程安全、与 host page cache 一致）。 */
int          virtio_mmio_blk_set_backend(virtio_mmio *v, const char *path);

void         virtio_mmio_free(virtio_mmio *v);

/* 绑定 NIC 后端（TX 帧将送 backend_send；backend 的 RX 注入同一 vdev）。 */
void         virtio_mmio_set_backend(virtio_mmio *v, virtio_net_backend *be);

/* 写入 net config 空间：MAC[6] + status(u16 LE，bit0=LINK_UP） */
void         virtio_mmio_net_set_config(virtio_mmio *v, const uint8_t mac[6],
                                        uint16_t status);

/* 推进一拍：把后端待注入帧写入 guest RX 缓冲（无缓冲则留在内部队列）。
 * 由 machine step hook 周期性调用，也可在 kick 时调用。 */
void         virtio_mmio_tick(virtio_mmio *v);

/* 后端 → 设备方向：提交一帧以太网帧（已由后端组装好，含 vnet_hdr 之外的部分？
 * 否：此接口要求「完整 virtio-net 净荷」= 10B virtio_net_hdr + 以太网帧）。
 * 返回 0 成功入队/投递，-1 丢弃（队列满/越界）。 */
int          virtio_mmio_net_rx(virtio_mmio *v, const uint8_t *pkt, size_t len);

/* 调试：name 支持 status/isr/features_ok/q<N>.ready/q<N>.num/q<N>.last_avail/
 * q<N>.used_idx/rx_pending/tx_frames/rx_frames/rx_dropped；成功返回 0。 */
int          virtio_mmio_dbg(virtio_mmio *v, const char *name, uint64_t *out);

/* ---- 宿主用户态 NIC/NAT 后端（core/virtio_net.c）---- */
typedef struct virtio_net_cfg {
    uint8_t  guest_mac[6];   /* 设备经 config 空间发给 guest 的 MAC */
    uint8_t  gw_mac[6];      /* 宿主网关（ARP 应答/回帧源 MAC） */
    uint32_t gw_ip;          /* 主机字节序，默认 10.0.2.2 */
    uint32_t guest_ip;       /* 主机字节序，入站映射目标，默认 10.0.2.15 */
    int      icmp_echo;      /* 对 gw_ip 的 ICMP echo request 代答 */
    int      udp_nat;        /* IPv4 UDP 出站 NAT + 回程改写 */
    int      tcp_relay;      /* TCP 中继（出站 + 入站监听） */
    int      listen_port;    /* 宿主监听端口（adb 5555），0=关闭 */
    uint16_t target_port;    /* 入站连接转发到 guest 的端口（默认 5555） */
} virtio_net_cfg;

/* 默认后端配置：10.0.2.15/10.0.2.2，MAC 52:54:00:12:34:56，ICMP+UDP+TCP 开，
 * 入站监听关。调用方按需覆盖。 */
void virtio_net_cfg_default(virtio_net_cfg *cfg);

virtio_net_backend *virtio_net_backend_new(const virtio_net_cfg *cfg,
                                           virtio_mmio *vdev);
void  virtio_net_backend_free(virtio_net_backend *b);

/* guest → 宿主：提交 guest TX 的以太网帧（不含 virtio_net_hdr） */
void  virtio_net_backend_send(virtio_net_backend *b,
                              const uint8_t *frame, size_t len);

/* 宿主 socket 推进：轮询 UDP/TCP 中继与监听；生成的帧经 vdev 注入 guest。
 * 非阻塞，可在 step hook 周期调用。 */
void  virtio_net_backend_poll(virtio_net_backend *b);

int   virtio_net_backend_dbg(virtio_net_backend *b, const char *name,
                             uint64_t *out);

#endif /* ARM_EMU_VIRTIO_H */
