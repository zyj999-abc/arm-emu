/* test_virtio.c — 波10：virtio-mmio transport + 宿主用户态 NIC/NAT 后端单测
 *
 * 覆盖：
 *  1. MMIO 寄存器识别（Magic/Version/DeviceID/VendorID/Features/NumMax）
 *  2. 协商 + FEATURES_OK 校验（含未 advertise 位的反向用例）
 *  3. TX 描述符链 → 后端帧计数 + used ring 回写 + IRQ48 pending/清除
 *  4. RX 缓冲投递 → 待注入帧投递到 guest RAM + used ring + 中断
 *  5. 未用 blk/console 槽不误触发（0x0A00_0200 走后备内存，非 virtio magic）
 *  6. 后端 ARP 代理 / ICMP echo 代答 / UDP 本地环回 NAT / TCP 出站中继环回
 *
 * 说明：本测试为白盒——经 e->regions 直接调已注册的 MMIO 回调（与 emu64
 * mem_read/write 的 MMIO 分发同一函数指针），virtqueue 环按 guest DMA
 * 语义直接写入 e->mem。另由 tests/test_core.c 的 emulated 程序覆盖
 * 「MMIO 地址路由」端到端路径。
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "../core/arm64.h"
#include "../core/arm64_internal.h"
#include "../core/machine.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static int failures = 0;
#define CHECK(cond, msg) do { \
    if (!(cond)) { printf("  FAIL: %s  (line %d)\n", msg, __LINE__); failures++; } \
    else         { printf("  ok:   %s\n", msg); } \
} while (0)

#define VNET_BASE   0x0A000000ull
#define VNET_BLK_BASE 0x0A000200ull
#define VNET_BLK2_BASE 0x0A000600ull

#define VRING_DESC_F_NEXT_   1
#define VRING_DESC_F_WRITE_  2

#define QSZ         8
#define DESC_PA     0x80000ull
#define AVAIL_T_PA  0x80100ull
#define USED_T_PA   0x80200ull
#define AVAIL_R_PA  0x80400ull
#define USED_R_PA   0x80500ull
#define TXBUF_PA    0x81000ull
#define RXBUF_PA    0x82000ull

#define IP(a, b, c, d) htonl(((uint32_t)(a) << 24) | ((uint32_t)(b) << 16) | \
                             ((uint32_t)(c) << 8) | (uint32_t)(d))

static emu64 *mk(size_t sz) {
    emu64 *e = emu64_new(sz);
    if (!e) { fprintf(stderr, "emu64_new failed\n"); exit(2); }
    return e;
}

/* ---- 直接调用已注册 MMIO 回调（与 mem_read/write 分发同一函数）---- */
static int find_region(emu64 *e, uint64_t addr) {
    for (int i = 0; i < e->nregions; i++)
        if (addr >= e->regions[i].start && addr < e->regions[i].end)
            return i;
    return -1;
}
static void mmio_wr(emu64 *e, uint64_t addr, uint64_t val) {
    int i = find_region(e, addr);
    if (i < 0) { fprintf(stderr, "mmio_wr: no region @%llx\n",
                          (unsigned long long)addr); exit(2); }
    e->regions[i].wr(addr - e->regions[i].start, 4, val, e->regions[i].user);
}
static uint64_t mmio_rd(emu64 *e, uint64_t addr) {
    int i = find_region(e, addr);
    uint64_t v = 0;
    if (i < 0) { fprintf(stderr, "mmio_rd: no region @%llx\n",
                          (unsigned long long)addr); exit(2); }
    e->regions[i].rd(addr - e->regions[i].start, 4, &v, e->regions[i].user);
    return v;
}

/* ---- guest RAM 小工具 ---- */
static void mem_w16(emu64 *e, uint64_t pa, uint16_t v) {
    e->mem[pa] = (uint8_t)v; e->mem[pa + 1] = (uint8_t)(v >> 8);
}
static uint16_t mem_r16(emu64 *e, uint64_t pa) {
    return (uint16_t)(e->mem[pa] | (e->mem[pa + 1] << 8));
}
static uint32_t mem_r32(emu64 *e, uint64_t pa) {
    uint32_t v = 0;
    for (int i = 0; i < 4; i++) v |= (uint32_t)e->mem[pa + i] << (8 * i);
    return v;
}
static void mem_set(emu64 *e, uint64_t pa, int byte, size_t n) {
    memset(e->mem + pa, byte, n);
}

/* ---- 建环 ---- */
static void vq_setup(emu64 *e, int qi, uint32_t qsize,
                     uint64_t desc, uint64_t avail, uint64_t used) {
    mmio_wr(e, VNET_BASE + VM_REG_QUEUE_SEL, qi);
    mmio_wr(e, VNET_BASE + VM_REG_QUEUE_NUM, qsize);
    mmio_wr(e, VNET_BASE + VM_REG_QUEUE_DESC_LOW, (uint32_t)desc);
    mmio_wr(e, VNET_BASE + VM_REG_QUEUE_DESC_HIGH, (uint32_t)(desc >> 32));
    mmio_wr(e, VNET_BASE + VM_REG_QUEUE_AVAIL_LOW, (uint32_t)avail);
    mmio_wr(e, VNET_BASE + VM_REG_QUEUE_AVAIL_HIGH, (uint32_t)(avail >> 32));
    mmio_wr(e, VNET_BASE + VM_REG_QUEUE_USED_LOW, (uint32_t)used);
    mmio_wr(e, VNET_BASE + VM_REG_QUEUE_USED_HIGH, (uint32_t)(used >> 32));
    mmio_wr(e, VNET_BASE + VM_REG_QUEUE_READY, 1);
}
static void desc_set(emu64 *e, uint64_t da, int d, uint64_t addr,
                     uint32_t len, int flags, int next) {
    uint8_t *p = e->mem + da + (uint64_t)d * 16;
    for (int i = 0; i < 8; i++) p[i] = (uint8_t)(addr >> (8 * i));
    for (int i = 0; i < 4; i++) p[8 + i] = (uint8_t)(len >> (8 * i));
    p[12] = (uint8_t)flags; p[13] = 0;
    p[14] = (uint8_t)next; p[15] = 0;
}
/* 向 RX 队列投递一个空缓冲（head 即描述符索引） */
static void avail_push(emu64 *e, uint64_t avail, uint16_t head);
static void rx_post(emu64 *e, int head) {
    desc_set(e, DESC_PA, head, RXBUF_PA, 2048, VRING_DESC_F_WRITE_, 0);
    avail_push(e, AVAIL_R_PA, head);
}

static void avail_push(emu64 *e, uint64_t avail, uint16_t head) {
    uint16_t idx = mem_r16(e, avail + 2);
    mem_w16(e, avail + 4 + 2 * (idx % QSZ), head);
    mem_w16(e, avail + 2, idx + 1);
}
static void used_get(emu64 *e, uint64_t used, int slot,
                     uint32_t *id, uint32_t *len) {
    *id = mem_r32(e, used + 4 + (uint64_t)slot * 8);
    *len = mem_r32(e, used + 8 + (uint64_t)slot * 8);
}

/* ---- 组包 ---- */
static uint32_t csum_sum(const uint8_t *p, size_t n, uint32_t sum) {
    for (size_t i = 0; i + 1 < n; i += 2) sum += (uint32_t)((p[i] << 8) | p[i + 1]);
    if (n & 1) sum += (uint32_t)(p[n - 1] << 8);
    while (sum >> 16) sum = (sum & 0xFFFF) + (sum >> 16);
    return sum;
}
static uint16_t ip_csum(const uint8_t *hdr, size_t n) {
    return (uint16_t)(~csum_sum(hdr, n, 0) & 0xFFFF);
}
static void put16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }

static size_t build_eth(uint8_t *b, const uint8_t *dst, const uint8_t *src,
                        uint16_t type) {
    memcpy(b, dst, 6);
    memcpy(b + 6, src, 6);
    put16(b + 12, type);
    return 14;
}
static size_t build_ip(uint8_t *b, uint32_t src, uint32_t dst, uint8_t proto,
                       const uint8_t *pl, size_t plen) {
    memset(b, 0, 20);
    b[0] = 0x45;
    put16(b + 2, (uint16_t)(20 + plen));
    b[8] = 64; b[9] = proto;
    memcpy(b + 12, &src, 4); memcpy(b + 16, &dst, 4);
    put16(b + 10, ip_csum(b, 20));
    if (plen) memcpy(b + 20, pl, plen);
    return 20 + plen;
}
static size_t build_icmp_echo(uint8_t *b, uint16_t ident) {
    memset(b, 0, 8);
    b[0] = 8; b[1] = 0;
    put16(b + 4, ident);
    put16(b + 6, 1);
    put16(b + 2, ip_csum(b, 8));
    return 8;
}
static size_t build_udp(uint8_t *b, uint16_t sport, uint16_t dport,
                        const uint8_t *pl, size_t plen) {
    put16(b, sport); put16(b + 2, dport);
    put16(b + 4, (uint16_t)(8 + plen));
    put16(b + 6, 0);            /* checksum 0（IPv4 允许） */
    if (plen) memcpy(b + 8, pl, plen);
    return 8 + plen;
}
static size_t build_tcp(uint8_t *b, uint16_t sport, uint16_t dport,
                        uint32_t seq, uint32_t ack, uint8_t flags,
                        const uint8_t *pl, size_t plen) {
    memset(b, 0, 20);
    put16(b, sport); put16(b + 2, dport);
    b[4] = (uint8_t)(seq >> 24); b[5] = (uint8_t)(seq >> 16);
    b[6] = (uint8_t)(seq >> 8);  b[7] = (uint8_t)seq;
    b[8] = (uint8_t)(ack >> 24); b[9] = (uint8_t)(ack >> 16);
    b[10] = (uint8_t)(ack >> 8); b[11] = (uint8_t)ack;
    b[12] = 0x50; b[13] = flags;
    put16(b + 14, 0xFFFF);
    if (plen) memcpy(b + 20, pl, plen);
    return 20 + plen;               /* 不计算校验和（测试仅解析用） */
}

static const uint8_t GMAC[6] = {0x52, 0x54, 0x00, 0x12, 0x34, 0x56};
static const uint8_t GWMC[6] = {0x52, 0x54, 0x00, 0x12, 0x34, 0x57};

/* 从 RXBUF 解析出的最近一帧 */
struct rxparse {
    uint16_t etype;
    uint8_t proto;
    uint32_t src_ip, dst_ip;
    uint8_t icmp_type;
    uint16_t sport, dport;
    uint32_t seq, ack;
    uint8_t tcp_flags;
    uint8_t payload[64];
    size_t payload_len;
};
static void parse_rx(const uint8_t *b, struct rxparse *r) {
    memset(r, 0, sizeof *r);
    r->etype = (uint16_t)((b[12] << 8) | b[13]);
    if (r->etype != 0x0800) return;
    const uint8_t *ip = b + 14;
    size_t ihl = (size_t)(ip[0] & 0xF) * 4;
    r->proto = ip[9];
    memcpy(&r->src_ip, ip + 12, 4);
    memcpy(&r->dst_ip, ip + 16, 4);
    if (r->proto == 1) r->icmp_type = ip[ihl];
    else if (r->proto == 17) {
        const uint8_t *u = ip + ihl;
        r->sport = (uint16_t)((u[0] << 8) | u[1]);
        r->dport = (uint16_t)((u[2] << 8) | u[3]);
        size_t ulen = (size_t)((u[4] << 8) | u[5]);
        size_t n = ulen > 8 && ulen - 8 < sizeof r->payload ? ulen - 8 : 0;
        memcpy(r->payload, u + 8, n);
        r->payload_len = n;
    } else if (r->proto == 6) {
        const uint8_t *t = ip + ihl;
        r->sport = (uint16_t)((t[0] << 8) | t[1]);
        r->dport = (uint16_t)((t[2] << 8) | t[3]);
        r->seq = ((uint32_t)t[4] << 24) | ((uint32_t)t[5] << 16) |
                 ((uint32_t)t[6] << 8) | t[7];
        r->ack = ((uint32_t)t[8] << 24) | ((uint32_t)t[9] << 16) |
                 ((uint32_t)t[10] << 8) | t[11];
        r->tcp_flags = t[13];
        size_t doff = (size_t)((t[12] >> 4) & 0xF) * 4;
        size_t total = (size_t)((ip[2] << 8) | ip[3]);
        size_t plen = total > ihl + doff ? total - ihl - doff : 0;
        if (plen > sizeof r->payload) plen = sizeof r->payload;
        memcpy(r->payload, t + doff, plen);
        r->payload_len = plen;
    }
}

/* ---------------- 1. transport ---------------- */
static void test_transport(void) {
    printf("== test_virtio_transport\n");
    /* 256MB：使 blk 槽（0x0A00_0200）落在后备内存内，可直接读零值验证占位 */
    emu64 *e = mk(256u << 20);
    armemu_machine *m = armemu_machine_default(e);
    if (!m) { fprintf(stderr, "machine alloc failed\n"); exit(2); }
    uint64_t v = 0;

    CHECK(find_region(e, VNET_BASE) >= 0, "net 槽 0x0A00_0000 已注册 MMIO");
    CHECK(mmio_rd(e, VNET_BASE + VM_REG_MAGIC_VALUE) == 0x74726976ull,
          "MagicValue = 0x74726976 (\"virt\")");
    CHECK(mmio_rd(e, VNET_BASE + VM_REG_VERSION) == 2, "Version = 2 (modern)");
    CHECK(mmio_rd(e, VNET_BASE + VM_REG_DEVICE_ID) == 1, "DeviceID = 1 (net)");
    CHECK(mmio_rd(e, VNET_BASE + VM_REG_VENDOR_ID) == 0x554D4551ull,
          "VendorID = 0x554D4551 (\"QEMU\")");
    mmio_wr(e, VNET_BASE + VM_REG_DEVICE_FEATURES_SEL, 0);
    CHECK(mmio_rd(e, VNET_BASE + VM_REG_DEVICE_FEATURES) == 0x10020ull,
          "DeviceFeatures[0] = MAC(bit5)|STATUS(bit16)");
    mmio_wr(e, VNET_BASE + VM_REG_DEVICE_FEATURES_SEL, 1);
    CHECK(mmio_rd(e, VNET_BASE + VM_REG_DEVICE_FEATURES) == 1ull,
          "DeviceFeatures[1] = VIRTIO_F_VERSION_1(bit32)");
    CHECK(mmio_rd(e, VNET_BASE + VM_REG_QUEUE_NUM_MAX) == 256,
          "QueueNumMax = 256");

    /* config 空间：MAC + link status */
    uint8_t mac[6];
    for (int i = 0; i < 6; i++)
        mac[i] = (uint8_t)mmio_rd(e, VNET_BASE + VM_REG_CONFIG + i);
    CHECK(memcmp(mac, GMAC, 6) == 0, "config MAC = 52:54:00:12:34:56");
    uint16_t lstatus = (uint16_t)mmio_rd(e, VNET_BASE + VM_REG_CONFIG + 6);
    CHECK((lstatus & 1) == 1, "config link status = LINK_UP");

    /* 波17：blk 槽（0x0A00_0200）已注册 virtio-mmio 设备（DeviceID=2）；
     * machine 默认无镜像后端（capacity=0），读写用例见 test_virtio_blk。 */
    CHECK(find_region(e, VNET_BLK_BASE) >= 0, "blk 槽 0x0A00_0200 已注册 MMIO");
    CHECK(mmio_rd(e, VNET_BLK_BASE + VM_REG_MAGIC_VALUE) == 0x74726976ull,
          "blk MagicValue = 0x74726976 (\"virt\")");
    CHECK(mmio_rd(e, VNET_BLK_BASE + VM_REG_VERSION) == 2, "blk Version = 2 (modern)");
    CHECK(mmio_rd(e, VNET_BLK_BASE + VM_REG_DEVICE_ID) == 2, "blk DeviceID = 2 (block)");
    CHECK(mmio_rd(e, VNET_BLK_BASE + VM_REG_VENDOR_ID) == 0x554D4551ull,
          "blk VendorID = \"QEMU\"");
    mmio_wr(e, VNET_BLK_BASE + VM_REG_DEVICE_FEATURES_SEL, 0);
    CHECK(mmio_rd(e, VNET_BLK_BASE + VM_REG_DEVICE_FEATURES) == 0x244ull,
          "blk DeviceFeatures[0] = SEG_MAX(bit2)|BLK_SIZE(bit6)|FLUSH(bit9)");
    mmio_wr(e, VNET_BLK_BASE + VM_REG_DEVICE_FEATURES_SEL, 1);
    CHECK(mmio_rd(e, VNET_BLK_BASE + VM_REG_DEVICE_FEATURES) == 1ull,
          "blk DeviceFeatures[1] = VIRTIO_F_VERSION_1(bit32)");
    CHECK(mmio_rd(e, VNET_BLK_BASE + VM_REG_QUEUE_NUM_MAX) == 256,
          "blk QueueNumMax = 256");

    /* 波22：第二 blk 槽（vendor/vdb，0x0A00_0600）已注册，默认 capacity=0。 */
    CHECK(find_region(e, VNET_BLK2_BASE) >= 0, "blk2 槽 0x0A00_0600 已注册 MMIO");
    CHECK(mmio_rd(e, VNET_BLK2_BASE + VM_REG_DEVICE_ID) == 2,
          "blk2 DeviceID = 2 (block)");
    CHECK(armemu_machine_dbg(m, "blk2_base", &v) == 0 && v == VNET_BLK2_BASE,
          "blk2_base = 0x0A00_0600");
    CHECK(armemu_machine_dbg(m, "blk2.capacity", &v) == 0 && v == 0,
          "blk2 默认无镜像 capacity=0");

    /* ---- 协商 ---- */
    mmio_wr(e, VNET_BASE + VM_REG_STATUS, 0);
    CHECK(mmio_rd(e, VNET_BASE + VM_REG_STATUS) == 0, "Status 写 0 复位");
    mmio_wr(e, VNET_BASE + VM_REG_STATUS,
            VM_STATUS_ACKNOWLEDGE | VM_STATUS_DRIVER);
    mmio_wr(e, VNET_BASE + VM_REG_DRIVER_FEATURES_SEL, 0);
    mmio_wr(e, VNET_BASE + VM_REG_DRIVER_FEATURES, 0x10020);
    mmio_wr(e, VNET_BASE + VM_REG_DRIVER_FEATURES_SEL, 1);
    mmio_wr(e, VNET_BASE + VM_REG_DRIVER_FEATURES, 1);
    mmio_wr(e, VNET_BASE + VM_REG_STATUS, VM_STATUS_FEATURES_OK);
    CHECK((mmio_rd(e, VNET_BASE + VM_REG_STATUS) & VM_STATUS_FEATURES_OK) != 0,
          "FEATURES_OK 置位（driver ⊆ device）");
    CHECK((mmio_rd(e, VNET_BASE + VM_REG_STATUS) & VM_STATUS_FAILED) == 0,
          "未置 FAILED");

    /* 反向：driver 认可未 advertise 位 → FEATURES_OK 清、FAILED 置 */
    mmio_wr(e, VNET_BASE + VM_REG_DRIVER_FEATURES_SEL, 0);
    mmio_wr(e, VNET_BASE + VM_REG_DRIVER_FEATURES, 0x10020 | (1u << 2));
    mmio_wr(e, VNET_BASE + VM_REG_STATUS, VM_STATUS_FEATURES_OK);
    CHECK((mmio_rd(e, VNET_BASE + VM_REG_STATUS) & VM_STATUS_FAILED) != 0,
          "反向：未 advertise 位 → FAILED");
    CHECK((mmio_rd(e, VNET_BASE + VM_REG_STATUS) & VM_STATUS_FEATURES_OK) == 0,
          "反向：FEATURES_OK 被清");
    /* 恢复合法协商再进 DRIVER_OK */
    mmio_wr(e, VNET_BASE + VM_REG_DRIVER_FEATURES_SEL, 0);
    mmio_wr(e, VNET_BASE + VM_REG_DRIVER_FEATURES, 0x10020);
    mmio_wr(e, VNET_BASE + VM_REG_STATUS, VM_STATUS_FEATURES_OK);
    mmio_wr(e, VNET_BASE + VM_REG_STATUS, VM_STATUS_DRIVER_OK);
    CHECK(armemu_machine_dbg(m, "net.status", &v) == 0 &&
          (v & VM_STATUS_DRIVER_OK) != 0, "DRIVER_OK 置位（设备可用）");

    /* ---- TX：构造 ICMP echo request → 后端应代答（rx_pending）---- */
    vq_setup(e, 1, QSZ, DESC_PA, AVAIL_T_PA, USED_T_PA);
    CHECK(armemu_machine_dbg(m, "net.q1.ready", &v) == 0 && v == 1,
          "TX 队列 ready");

    uint8_t frame[256];
    size_t en = build_eth(frame, GWMC, GMAC, 0x0800);
    uint8_t icmp[8];
    size_t in = build_icmp_echo(icmp, 0x1234);
    size_t flen = en + build_ip(frame + en, IP(10, 0, 2, 15), IP(10, 0, 2, 2),
                                1, icmp, in);

    mem_set(e, TXBUF_PA, 0, 16);
    memcpy(e->mem + TXBUF_PA + VNET_HDR_LEN, frame, flen);
    desc_set(e, DESC_PA, 0, TXBUF_PA, VNET_HDR_LEN, VRING_DESC_F_NEXT_, 1);
    desc_set(e, DESC_PA, 1, TXBUF_PA + VNET_HDR_LEN, (uint32_t)flen, 0, 0);
    mem_w16(e, AVAIL_T_PA + 2, 0);
    avail_push(e, AVAIL_T_PA, 0);
    mmio_wr(e, VNET_BASE + VM_REG_QUEUE_NOTIFY, 1);

    CHECK(armemu_machine_dbg(m, "netbe.frames_in", &v) == 0 && v == 1,
          "TX 帧到达后端 frames_in=1");
    CHECK(armemu_machine_dbg(m, "net.tx_frames", &v) == 0 && v == 1,
          "transport tx_frames=1");
    CHECK(armemu_machine_dbg(m, "net.tx_bytes", &v) == 0 && v == flen,
          "transport tx_bytes = 以太网帧长");
    CHECK(armemu_machine_dbg(m, "netbe.icmp_req", &v) == 0 && v == 1,
          "后端收到 ICMP echo request");
    CHECK(armemu_machine_dbg(m, "netbe.icmp_reply", &v) == 0 && v == 1,
          "后端代答 ICMP echo reply");
    CHECK(armemu_machine_dbg(m, "net.rx_pending", &v) == 0 && v == 1,
          "无 RX 缓冲时回复进入待注入队列");

    uint32_t uid = 0, ulen = 0;
    used_get(e, USED_T_PA, 0, &uid, &ulen);
    CHECK(uid == 0 && ulen == 0, "TX used ring 回写 id=0,len=0");
    CHECK(mem_r16(e, USED_T_PA + 2) == 1, "TX used.idx 递增到 1");
    CHECK(armemu_machine_dbg(m, "gic.pending.1", &v) == 0 && (v & (1u << 16)),
          "IRQ48 GIC pending 置位");

    uint64_t isr = mmio_rd(e, VNET_BASE + VM_REG_INTERRUPT_STATUS);
    CHECK((isr & VM_ISR_USED_RING) != 0, "ISR bit0 = used ring");
    CHECK(armemu_machine_dbg(m, "gic.pending.1", &v) == 0 && (v & (1u << 16)) == 0,
          "读 ISR 后 IRQ48 pending 撤销（电平语义）");

    /* ---- RX：投递空缓冲 → 待注入回复落 guest RAM ---- */
    vq_setup(e, 0, QSZ, DESC_PA, AVAIL_R_PA, USED_R_PA);
    mem_set(e, RXBUF_PA, 0xAA, 2048);
    rx_post(e, 0);
    mmio_wr(e, VNET_BASE + VM_REG_QUEUE_NOTIFY, 0);

    CHECK(armemu_machine_dbg(m, "net.rx_frames", &v) == 0 && v == 1,
          "RX 回复投递 rx_frames=1");
    struct rxparse rp;
    parse_rx(e->mem + RXBUF_PA + VNET_HDR_LEN, &rp);
    CHECK(rp.etype == 0x0800 && rp.proto == 1 && rp.icmp_type == 0,
          "RX 载荷 = ICMP echo reply (type 0)");
    CHECK(rp.src_ip == IP(10, 0, 2, 2) && rp.dst_ip == IP(10, 0, 2, 15),
          "RX IP src/dst 正确（gw→guest）");
    used_get(e, USED_R_PA, 0, &uid, &ulen);
    CHECK(uid == 0 && ulen == VNET_HDR_LEN + 42, "RX used.id=0、len=hdr(12)+帧长(42)");
    CHECK(mem_r16(e, USED_R_PA + 2) == 1, "RX used.idx 递增到 1");
    CHECK(armemu_machine_dbg(m, "net.rx_dropped", &v) == 0 && v == 0,
          "无丢弃");

    /* 反向：非法 QueueNum 被拒（非 2 的幂 / 超上限） */
    mmio_wr(e, VNET_BASE + VM_REG_QUEUE_SEL, 1);
    mmio_wr(e, VNET_BASE + VM_REG_QUEUE_NUM, 999);
    CHECK(armemu_machine_dbg(m, "net.q1.num", &v) == 0 && v == QSZ,
          "反向：QueueNum=999 被拒（保持 8）");
    mmio_wr(e, VNET_BASE + VM_REG_QUEUE_NUM, 6);
    CHECK(armemu_machine_dbg(m, "net.q1.num", &v) == 0 && v == QSZ,
          "反向：QueueNum=6（非 2 幂）被拒");

    armemu_machine_free(m);
    emu64_free(e);
}

/* 独立 transport + 后端对（不经 machine，走公开 API） */
static void net_setup(emu64 **e, virtio_mmio **v, virtio_net_backend **b) {
    *e = mk(1u << 20);
    *v = virtio_mmio_net_new(*e, VNET_BASE, 48, NULL, NULL);
    if (!*v) { fprintf(stderr, "virtio new failed\n"); exit(2); }
    *b = virtio_net_backend_new(NULL, *v);
    if (!*b) { fprintf(stderr, "backend new failed\n"); exit(2); }
    virtio_mmio_set_backend(*v, *b);
}

/* ---------------- 2. 后端 ARP / ICMP ---------------- */
static void test_backend_arp_icmp(void) {
    printf("== test_virtio_net_backend_arp_icmp\n");
    emu64 *e; virtio_mmio *vv; virtio_net_backend *bb;
    net_setup(&e, &vv, &bb);
    uint64_t v = 0;

    vq_setup(e, 0, QSZ, DESC_PA, AVAIL_R_PA, USED_R_PA);
    mem_set(e, RXBUF_PA, 0, 2048);
    rx_post(e, 0);
    rx_post(e, 1);          /* ARP reply 用 head0，随后 ICMP reply 用 head1 */
    mmio_wr(e, VNET_BASE + VM_REG_QUEUE_NOTIFY, 0);

    /* ARP request: who-has 10.0.2.2? tell 10.0.2.15 */
    uint8_t arp[64];
    size_t en = build_eth(arp, (const uint8_t *)"\xff\xff\xff\xff\xff\xff",
                          GMAC, 0x0806);
    uint8_t *a = arp + en;
    put16(a, 1); put16(a + 2, 0x0800); a[4] = 6; a[5] = 4; put16(a + 6, 1);
    memcpy(a + 8, GMAC, 6);
    uint32_t spa = IP(10, 0, 2, 15), tpa = IP(10, 0, 2, 2);
    memcpy(a + 14, &spa, 4);
    memset(a + 18, 0, 6);
    memcpy(a + 24, &tpa, 4);
    virtio_net_backend_send(bb, arp, en + 28);

    CHECK(virtio_net_backend_dbg(bb, "arp_req", &v) == 0 && v == 1,
          "ARP request 计数 1");
    CHECK(virtio_net_backend_dbg(bb, "arp_reply", &v) == 0 && v == 1,
          "ARP reply 计数 1");
    CHECK(virtio_mmio_dbg(vv, "rx_frames", &v) == 0 && v == 1,
          "ARP reply 已投递 guest");
    const uint8_t *rb = e->mem + RXBUF_PA + VNET_HDR_LEN;
    CHECK(rb[12] == 0x08 && rb[13] == 0x06, "回帧 EtherType = ARP");
    CHECK(memcmp(rb, GMAC, 6) == 0, "ARP reply dst MAC = guest");
    CHECK(memcmp(rb + 6, GWMC, 6) == 0, "ARP reply src MAC = 网关");
    const uint8_t *rr = rb + 14;
    CHECK(rr[7] == 2, "ARP op = reply(2)");
    CHECK(memcmp(rr + 8, GWMC, 6) == 0, "ARP sha = 网关 MAC");
    uint32_t rspa;
    memcpy(&rspa, rr + 14, 4);
    CHECK(rspa == IP(10, 0, 2, 2), "ARP spa = 10.0.2.2");

    /* ICMP echo request → reply */
    uint8_t frame[256];
    en = build_eth(frame, GWMC, GMAC, 0x0800);
    uint8_t icmp[8];
    size_t in = build_icmp_echo(icmp, 0xBEEF);
    size_t flen = en + build_ip(frame + en, IP(10, 0, 2, 15), IP(10, 0, 2, 2),
                                1, icmp, in);
    virtio_net_backend_send(bb, frame, flen);
    CHECK(virtio_net_backend_dbg(bb, "icmp_reply", &v) == 0 && v == 1,
          "ICMP echo reply 计数 1");
    struct rxparse rp;
    parse_rx(e->mem + RXBUF_PA + VNET_HDR_LEN, &rp);
    CHECK(rp.proto == 1 && rp.icmp_type == 0, "回帧 = ICMP type 0");

    /* 反向：发往非网关的 ICMP 不代答 */
    size_t flen2 = en + build_ip(frame + en, IP(10, 0, 2, 15), IP(8, 8, 8, 8),
                                 1, icmp, in);
    virtio_net_backend_send(bb, frame, flen2);
    CHECK(virtio_net_backend_dbg(bb, "icmp_reply", &v) == 0 && v == 1,
          "反向：dst≠gw 的 ICMP 不代答");

    virtio_net_backend_free(bb);
    virtio_mmio_free(vv);
    emu64_free(e);
}

/* ---------------- 3. 后端 UDP 本地环回 NAT ---------------- */
static void test_backend_udp_loopback(void) {
    printf("== test_virtio_net_udp_loopback\n");
    emu64 *e; virtio_mmio *vv; virtio_net_backend *bb;
    net_setup(&e, &vv, &bb);
    uint64_t v = 0;

    /* 宿主 UDP echo server（127.0.0.1 临时端口） */
    int srv = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sa.sin_port = 0;
    if (bind(srv, (struct sockaddr *)&sa, sizeof sa) != 0) {
        perror("bind"); exit(2);
    }
    socklen_t sl = sizeof sa;
    getsockname(srv, (struct sockaddr *)&sa, &sl);
    uint16_t sport_host = ntohs(sa.sin_port);
    int fl = fcntl(srv, F_GETFL, 0);
    fcntl(srv, F_SETFL, fl | O_NONBLOCK);

    vq_setup(e, 0, QSZ, DESC_PA, AVAIL_R_PA, USED_R_PA);
    mem_set(e, RXBUF_PA, 0, 2048);
    rx_post(e, 0);
    mmio_wr(e, VNET_BASE + VM_REG_QUEUE_NOTIFY, 0);

    /* guest → 127.0.0.1:echo 的 UDP 数据报 */
    uint8_t frame[256];
    size_t en = build_eth(frame, GWMC, GMAC, 0x0800);
    uint8_t udp[8 + 8];
    size_t un = build_udp(udp, 40000, sport_host, (const uint8_t *)"ping", 4);
    size_t flen = en + build_ip(frame + en, IP(10, 0, 2, 15),
                                IP(127, 0, 0, 1), 17, udp, un);
    virtio_net_backend_send(bb, frame, flen);
    CHECK(virtio_net_backend_dbg(bb, "udp_tx", &v) == 0 && v == 1,
          "UDP 流建立并发出 udp_tx=1");

    /* 宿主 echo server 收到并回包 */
    uint8_t buf[64];
    struct sockaddr_in peer;
    socklen_t pl = sizeof peer;
    ssize_t n = -1;
    for (int i = 0; i < 50; i++) {
        n = recvfrom(srv, buf, sizeof buf, 0, (struct sockaddr *)&peer, &pl);
        if (n >= 0) break;
        usleep(20000);
    }
    CHECK(n == 4 && memcmp(buf, "ping", 4) == 0, "宿主 echo 服务收到 guest 数据");
    sendto(srv, "pong", 4, 0, (struct sockaddr *)&peer, sizeof peer);

    virtio_net_backend_poll(bb);
    CHECK(virtio_net_backend_dbg(bb, "udp_rx", &v) == 0 && v == 1,
          "回程 UDP 被后端接收 udp_rx=1");
    CHECK(virtio_mmio_dbg(vv, "rx_frames", &v) == 0 && v == 1,
          "回程帧投递 guest");
    struct rxparse rp;
    parse_rx(e->mem + RXBUF_PA + VNET_HDR_LEN, &rp);
    CHECK(rp.proto == 17 && rp.payload_len == 4 && memcmp(rp.payload, "pong", 4) == 0,
          "guest 收到 UDP 载荷 pong");
    CHECK(rp.src_ip == IP(127, 0, 0, 1) && rp.dst_ip == IP(10, 0, 2, 15),
          "回程 IP src/dst 改写正确");
    CHECK(rp.sport == sport_host && rp.dport == 40000, "回程端口改写正确");

    close(srv);
    virtio_net_backend_free(bb);
    virtio_mmio_free(vv);
    emu64_free(e);
}

/* ---------------- 4. 后端 TCP 出站中继环回 ---------------- */
static void test_backend_tcp_loopback(void) {
    printf("== test_virtio_net_tcp_loopback\n");
    emu64 *e; virtio_mmio *vv; virtio_net_backend *bb;
    net_setup(&e, &vv, &bb);
    uint64_t v = 0;

    int ls = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sa.sin_port = 0;
    if (bind(ls, (struct sockaddr *)&sa, sizeof sa) != 0 || listen(ls, 1) != 0) {
        perror("listen"); exit(2);
    }
    socklen_t sl = sizeof sa;
    getsockname(ls, (struct sockaddr *)&sa, &sl);
    uint16_t lport = ntohs(sa.sin_port);

    vq_setup(e, 0, QSZ, DESC_PA, AVAIL_R_PA, USED_R_PA);
    mem_set(e, RXBUF_PA, 0, 2048);
    for (int h = 0; h < QSZ - 1; h++) rx_post(e, h);   /* 多帧依次投递 */
    mmio_wr(e, VNET_BASE + VM_REG_QUEUE_NOTIFY, 0);

    /* guest SYN → 后端代连宿主 127.0.0.1:lport */
    uint8_t frame[256];
    size_t en = build_eth(frame, GWMC, GMAC, 0x0800);
    uint8_t tcp[20];
    size_t tn = build_tcp(tcp, 50000, lport, 1000, 0, 0x02, NULL, 0);
    size_t flen = en + build_ip(frame + en, IP(10, 0, 2, 15),
                                IP(127, 0, 0, 1), 6, tcp, tn);
    virtio_net_backend_send(bb, frame, flen);
    CHECK(virtio_net_backend_dbg(bb, "tcp_out", &v) == 0 && v == 1,
          "TCP 出站会话建立 tcp_out=1");

    /* 等 SYN|ACK 落到 guest RXBUF（连接本地即时完成） */
    struct rxparse rp;
    int got = 0;
    for (int i = 0; i < 50; i++) {
        virtio_net_backend_poll(bb);
        parse_rx(e->mem + RXBUF_PA + VNET_HDR_LEN, &rp);
        if (rp.proto == 6 && (rp.tcp_flags & 0x12) == 0x12) { got = 1; break; }
        usleep(20000);
    }
    CHECK(got, "guest 收到 SYN|ACK");
    CHECK(rp.sport == lport && rp.dport == 50000, "SYN|ACK 端口对");
    CHECK(rp.ack == 1001, "SYN|ACK ack = 1001");
    uint32_t isn = rp.seq;

    /* guest ACK|PSH "hello" */
    uint8_t data[] = "hello";
    uint8_t seg[20 + 5];
    size_t dn = build_tcp(seg, 50000, lport, 1001, isn + 1, 0x18, data, 5);
    flen = en + build_ip(frame + en, IP(10, 0, 2, 15), IP(127, 0, 0, 1), 6,
                         seg, dn);
    virtio_net_backend_send(bb, frame, flen);

    /* 宿主 accept 并收数据 */
    int conn = -1;
    for (int i = 0; i < 50 && conn < 0; i++) {
        struct pollfd pfd = { ls, POLLIN, 0 };
        if (poll(&pfd, 1, 20) > 0) {
            conn = accept(ls, NULL, NULL);
        }
        virtio_net_backend_poll(bb);
    }
    CHECK(conn >= 0, "宿主服务端 accept 成功");
    char rb[64];
    ssize_t rn = -1;
    for (int i = 0; i < 50; i++) {
        rn = recv(conn, rb, sizeof rb, 0);
        if (rn > 0) break;
        virtio_net_backend_poll(bb);
        usleep(20000);
    }
    CHECK(rn == 5 && memcmp(rb, "hello", 5) == 0, "宿主服务端收到 hello");

    /* 宿主回 "world" → guest RX */
    send(conn, "world", 5, MSG_NOSIGNAL);
    int ok = 0;
    for (int i = 0; i < 50; i++) {
        virtio_net_backend_poll(bb);
        parse_rx(e->mem + RXBUF_PA + VNET_HDR_LEN, &rp);
        if (rp.proto == 6 && rp.payload_len == 5 &&
            memcmp(rp.payload, "world", 5) == 0) { ok = 1; break; }
        usleep(20000);
    }
    CHECK(ok, "guest 收到 TCP 回载荷 world");
    CHECK(rp.ack == 1006, "guest 侧 ack 序号推进正确");

    close(conn);
    close(ls);
    virtio_net_backend_free(bb);
    virtio_mmio_free(vv);
    emu64_free(e);
}

/* ---------------- 5. virtio-blk（波17） ---------------- */
#define BLK_BASE   0x0A000200ull
#define BLKIMG     "build/w17-blk-test.img"
#define BLK_IMG_SZ (2u << 20)
#define BLK_NSEC   (BLK_IMG_SZ / 512u)
/* desc 表 32×16B = 0x200，环地址须避开其覆盖区（0x80000..0x80200） */
#define BLK_DESC_PA  0x80000ull
#define BLK_AVAIL_PA 0x80300ull
#define BLK_USED_PA  0x80400ull
#define BLK_HDR_PA   0x81000ull
#define BLK_DATA_PA  0x82000ull

static int blk_irq_pend;
static void blk_irq_cb(void *user, int irq, int level) {
    (void)user; (void)irq;
    blk_irq_pend = level;
}
static void blk_wr_le32(emu64 *e, uint64_t pa, uint32_t v) {
    for (int i = 0; i < 4; i++) e->mem[pa + i] = (uint8_t)(v >> (8 * i));
}
static void blk_wr_le64(emu64 *e, uint64_t pa, uint64_t v) {
    for (int i = 0; i < 8; i++) e->mem[pa + i] = (uint8_t)(v >> (8 * i));
}
static void blk_hdr_set(emu64 *e, uint32_t type, uint64_t sector) {
    blk_wr_le32(e, BLK_HDR_PA, type);
    blk_wr_le32(e, BLK_HDR_PA + 4, 0);
    blk_wr_le64(e, BLK_HDR_PA + 8, sector);
}
static void blk_vq_setup(emu64 *e) {
    mmio_wr(e, BLK_BASE + VM_REG_QUEUE_SEL, 0);
    mmio_wr(e, BLK_BASE + VM_REG_QUEUE_NUM, 32);   /* 描述符索引到 20，需 >8 */
    mmio_wr(e, BLK_BASE + VM_REG_QUEUE_DESC_LOW, (uint32_t)BLK_DESC_PA);
    mmio_wr(e, BLK_BASE + VM_REG_QUEUE_DESC_HIGH, 0);
    mmio_wr(e, BLK_BASE + VM_REG_QUEUE_AVAIL_LOW, (uint32_t)BLK_AVAIL_PA);
    mmio_wr(e, BLK_BASE + VM_REG_QUEUE_AVAIL_HIGH, 0);
    mmio_wr(e, BLK_BASE + VM_REG_QUEUE_USED_LOW, (uint32_t)BLK_USED_PA);
    mmio_wr(e, BLK_BASE + VM_REG_QUEUE_USED_HIGH, 0);
    mmio_wr(e, BLK_BASE + VM_REG_QUEUE_READY, 1);
}
static void blk_negotiate(emu64 *e) {
    mmio_wr(e, BLK_BASE + VM_REG_STATUS, 0);
    mmio_wr(e, BLK_BASE + VM_REG_STATUS,
            VM_STATUS_ACKNOWLEDGE | VM_STATUS_DRIVER);
    mmio_wr(e, BLK_BASE + VM_REG_DRIVER_FEATURES_SEL, 0);
    mmio_wr(e, BLK_BASE + VM_REG_DRIVER_FEATURES,
            (1u << VBLK_F_SEG_MAX) | (1u << VBLK_F_BLK_SIZE) |
            (1u << VBLK_F_FLUSH));
    mmio_wr(e, BLK_BASE + VM_REG_DRIVER_FEATURES_SEL, 1);
    mmio_wr(e, BLK_BASE + VM_REG_DRIVER_FEATURES, 1);
    mmio_wr(e, BLK_BASE + VM_REG_STATUS, VM_STATUS_FEATURES_OK);
    mmio_wr(e, BLK_BASE + VM_REG_STATUS, VM_STATUS_DRIVER_OK);
}
static void blk_avail_push(emu64 *e, uint16_t head) {
    uint16_t idx = mem_r16(e, BLK_AVAIL_PA + 2);
    mem_w16(e, BLK_AVAIL_PA + 4 + 2 * (idx % 32), head);
    mem_w16(e, BLK_AVAIL_PA + 2, idx + 1);
}

/* 标准三段链：header(16B,可读) + data(dlen,dir) + status(1B,WRITE) */
static void blk_req(emu64 *e, uint16_t h, uint32_t type, uint64_t sector,
                    uint32_t dlen, int data_write) {
    blk_hdr_set(e, type, sector);
    desc_set(e, BLK_DESC_PA, h, BLK_HDR_PA, 16, VRING_DESC_F_NEXT_, h + 1);
    desc_set(e, BLK_DESC_PA, h + 1, BLK_DATA_PA, dlen,
             (data_write ? VRING_DESC_F_WRITE_ : 0) | VRING_DESC_F_NEXT_, h + 2);
    desc_set(e, BLK_DESC_PA, h + 2, BLK_DATA_PA + dlen, 1,
             VRING_DESC_F_WRITE_, 0);
    blk_avail_push(e, h);
    mmio_wr(e, BLK_BASE + VM_REG_QUEUE_NOTIFY, 0);
}
/* header + status（flush / 非法类型用例） */
static void blk_req_nodata(emu64 *e, uint16_t h, uint32_t type) {
    blk_hdr_set(e, type, 0);
    desc_set(e, BLK_DESC_PA, h, BLK_HDR_PA, 16, VRING_DESC_F_NEXT_, h + 1);
    desc_set(e, BLK_DESC_PA, h + 1, BLK_DATA_PA, 1, VRING_DESC_F_WRITE_, 0);
    blk_avail_push(e, h);
    mmio_wr(e, BLK_BASE + VM_REG_QUEUE_NOTIFY, 0);
}

static uint8_t blk_pat(uint64_t off) {
    return (uint8_t)(off * 31 + (off >> 9) * 17);
}

static void test_virtio_blk(void) {
    printf("== test_virtio_blk_read_write\n");
    uint64_t v = 0;
    unlink(BLKIMG);
    int fd = open(BLKIMG, O_RDWR | O_CREAT | O_TRUNC, 0644);
    CHECK(fd >= 0, "准备 blk 测试镜像");
    uint8_t sec[512];
    for (uint32_t s = 0; s < BLK_NSEC; s++) {
        for (int i = 0; i < 512; i++)
            sec[i] = blk_pat((uint64_t)s * 512 + i);
        ssize_t w = pwrite(fd, sec, 512, (off_t)s * 512);
        if (w != 512) { CHECK(0, "镜像填充 pwrite"); break; }
    }
    close(fd);

    emu64 *e = mk(256u << 20);
    virtio_mmio *bdev = virtio_mmio_blk_new(e, BLK_BASE, 49, blk_irq_cb,
                                            NULL, BLKIMG);
    CHECK(bdev != NULL, "virtio-mmio blk_new");
    CHECK(virtio_mmio_dbg(bdev, "capacity", &v) == 0 && v == BLK_NSEC,
          "config capacity = 文件扇区数");
    CHECK(virtio_mmio_dbg(bdev, "blk_size", &v) == 0 && v == 512,
          "config blk_size = 512");
    /* 真核实测 virtio_mmio vm_get_config 按 4B readl 读 blk_size，
     * 旧实现只回首字节 → 内核报 "invalid block size: 0x0"（波17 修复） */
    CHECK(mmio_rd(e, BLK_BASE + VM_REG_CONFIG + 20) == 512,
          "config blk_size 4B 小端读取 = 512");
    CHECK(mmio_rd(e, BLK_BASE + VM_REG_CONFIG + 24) == 0,
          "config 保留区读 0（不越界脏值）");
    blk_negotiate(e);
    blk_vq_setup(e);
    CHECK(virtio_mmio_dbg(bdev, "q0.ready", &v) == 0 && v == 1, "blk 队列 ready");

    uint8_t expect[512];

    /* 1) IN：读 sector 7，单数据描述符 */
    mem_set(e, BLK_DATA_PA, 0xAA, 512 + 1);
    blk_req(e, 0, VBLK_T_IN, 7, 512, 1);
    uint32_t uid = 0, ulen = 0;
    used_get(e, BLK_USED_PA, 0, &uid, &ulen);
    CHECK(uid == 0 && ulen == 512, "IN used.id=0、len=512");
    int rfd = open(BLKIMG, O_RDONLY);
    CHECK(rfd >= 0, "重开镜像校验");
    CHECK(pread(rfd, expect, 512, 7 * 512) == 512, "宿主预读期望数据");
    CHECK(memcmp(e->mem + BLK_DATA_PA, expect, 512) == 0,
          "IN 数据与宿主镜像一致");
    CHECK(e->mem[BLK_DATA_PA + 512] == VBLK_S_OK, "IN status = OK");
    CHECK(blk_irq_pend == 1, "blk 完成拉高 IRQ49（回调 pending）");
    CHECK(virtio_mmio_dbg(bdev, "blk_reads", &v) == 0 && v == 1,
          "blk_reads=1");

    /* 2) IN 跨两个数据描述符（256+256），验证链式拼接 */
    mem_set(e, BLK_DATA_PA, 0x55, 512 + 1);
    blk_hdr_set(e, VBLK_T_IN, 8);
    desc_set(e, BLK_DESC_PA, 8, BLK_HDR_PA, 16, VRING_DESC_F_NEXT_, 9);
    desc_set(e, BLK_DESC_PA, 9, BLK_DATA_PA, 256, VRING_DESC_F_WRITE_ |
             VRING_DESC_F_NEXT_, 10);
    desc_set(e, BLK_DESC_PA, 10, BLK_DATA_PA + 256, 256, VRING_DESC_F_WRITE_ |
             VRING_DESC_F_NEXT_, 11);
    desc_set(e, BLK_DESC_PA, 11, BLK_DATA_PA + 512, 1, VRING_DESC_F_WRITE_, 0);
    blk_avail_push(e, 8);
    mmio_wr(e, BLK_BASE + VM_REG_QUEUE_NOTIFY, 0);
    used_get(e, BLK_USED_PA, 1, &uid, &ulen);
    CHECK(uid == 8 && ulen == 512, "IN 分段 used.id=8、len=512");
    CHECK(pread(rfd, expect, 512, 8 * 512) == 512, "宿主预读 sector 8");
    CHECK(memcmp(e->mem + BLK_DATA_PA, expect, 512) == 0,
          "IN 多描述符拼接一致");
    CHECK(e->mem[BLK_DATA_PA + 512] == VBLK_S_OK, "分段 IN status = OK");

    /* 3) OUT：写 sector 9，回读宿主文件与 guest 再读三重一致 */
    for (int i = 0; i < 512; i++)
        e->mem[BLK_DATA_PA + i] = (uint8_t)(0x100 - i);   /* 与镜像 pattern 不同 */
    blk_req(e, 12, VBLK_T_OUT, 9, 512, 0);
    used_get(e, BLK_USED_PA, 2, &uid, &ulen);
    CHECK(uid == 12 && ulen == 0, "OUT used.id=12、len=0");
    CHECK(pread(rfd, expect, 512, 9 * 512) == 512 &&
          memcmp(expect, e->mem + BLK_DATA_PA, 512) == 0,
          "OUT 落盘内容 = guest 数据");
    mem_set(e, BLK_DATA_PA, 0x33, 512 + 1);
    blk_req(e, 15, VBLK_T_IN, 9, 512, 1);
    used_get(e, BLK_USED_PA, 3, &uid, &ulen);
    CHECK(uid == 15 && ulen == 512, "回读 used.id=15、len=512");
    CHECK(memcmp(e->mem + BLK_DATA_PA, expect, 512) == 0,
          "IN 回读 sector 9 = 写入数据");
    CHECK(virtio_mmio_dbg(bdev, "blk_writes", &v) == 0 && v == 1,
          "blk_writes=1");

    /* 4) FLUSH：status OK，fdatasync 计数 */
    blk_req_nodata(e, 18, VBLK_T_FLUSH);
    used_get(e, BLK_USED_PA, 4, &uid, &ulen);
    CHECK(uid == 18 && e->mem[BLK_DATA_PA] == VBLK_S_OK,
          "FLUSH status = OK");
    CHECK(virtio_mmio_dbg(bdev, "blk_flush", &v) == 0 && v == 1,
          "blk_flush=1");

    /* 5) 反向：未支持请求类型 → UNSUPP */
    blk_req_nodata(e, 20, 0x77);
    used_get(e, BLK_USED_PA, 5, &uid, &ulen);
    CHECK(uid == 20 && e->mem[BLK_DATA_PA] == VBLK_S_UNSUPP,
          "反向：未知类型 status = UNSUPP(2)");
    CHECK(virtio_mmio_dbg(bdev, "blk_errors", &v) == 0 && v >= 1,
          "反向：错误计数非零");
    CHECK(virtio_mmio_dbg(bdev, "blk_bytes", &v) == 0 && v == 2048,
          "blk_bytes = 成功传输总量（IN×3 + OUT×1，512×4）");

    close(rfd);
    virtio_mmio_free(bdev);
    emu64_free(e);
    unlink(BLKIMG);
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    test_transport();
    test_backend_arp_icmp();
    test_backend_udp_loopback();
    test_backend_tcp_loopback();
    test_virtio_blk();
    printf("test_virtio: failures=%d\n", failures);
    return failures ? 1 : 0;
}
