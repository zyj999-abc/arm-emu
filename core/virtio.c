/* virtio.c — virtio-mmio modern(v2) transport 实现（波10：virtio-net）
 *
 * 设计依据 docs/design/devices.md §2.2：
 *  - 同步推进：QueueNotify 时解析 TX avail ring；RX 由后端帧触发 used ring 回写。
 *  - 队列地址为 GPA，直接索引 e->mem（设备 DMA 语义，不经 MMU 翻译）。
 *  - 只 advertise VIRTIO_NET_F_MAC(bit0)、VIRTIO_NET_F_STATUS(bit16)、
 *    VIRTIO_F_VERSION_1(bit32)；不 advertise CSUM/GSO/MRG_RXBUF/INDIRECT。
 */
#define _GNU_SOURCE             /* pread/pwrite/fdatasync（POSIX） */
#include "virtio.h"
#include "arm64_internal.h"

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define VM_SLOT_SIZE        0x200
#define VM_QUEUE_NUM_MAX    VNET_QUEUE_NUM_MAX   /* 两设备相同：256 */
#define VM_MAX_DESC_CHAIN   64      /* net 防环上限；blk 用 VBLK_MAX_CHAIN */
/* 净荷前缀长度见 virtio.h VNET_HDR_LEN（VERSION_1 → 12B） */

/* 描述符标志 */
#define VRING_DESC_F_NEXT   0x1
#define VRING_DESC_F_WRITE  0x2

struct virtio_queue {
    uint32_t num, num_max;
    uint32_t ready;
    uint64_t desc, avail, used;
    uint16_t last_avail;            /* 已处理到的 avail idx（下一次 +1） */
    /* RX 已 posting 的空缓冲（desc head）队列 */
    uint16_t post_head, post_tail;  /* 环形队列头尾（容量 qsize） */
    uint16_t post_q[VNET_QUEUE_NUM_MAX];
    uint32_t post_cap[VNET_QUEUE_NUM_MAX];
};

struct virtio_mmio {
    emu64 *e;
    uint64_t base;
    int irq;
    virtio_irq_fn irq_fn;
    void *irq_user;

    uint32_t dev_features[2];
    uint32_t drv_features[2];
    uint32_t features_sel, drv_sel;
    uint32_t cur_q;
    uint8_t  status;
    uint8_t  isr;
    uint8_t  dev_id;                /* 1=net, 2=blk */
    uint8_t  num_queues;            /* net 2, blk 1 */
    uint32_t config_len;            /* net 8, blk 32 */
    uint8_t  config[VM_CONFIG_MAX];

    struct virtio_queue q[VNET_NUM_QUEUES];   /* 容量 2，blk 只用 q[0] */
    virtio_net_backend *be;

    /* blk 后端：宿主 raw image（pread/pwrite 定位读写） */
    int      blk_fd;
    uint64_t blk_capacity;          /* 512B 扇区数 */

    /* 后端待注入帧（无 RX 缓冲时暂存） */
    struct rx_frame { uint8_t *data; uint16_t len; } rxq[VNET_RX_PENDING_MAX];
    int rxq_head, rxq_tail, rxq_count;

    uint64_t stat_tx_frames, stat_tx_bytes;
    uint64_t stat_rx_frames, stat_rx_bytes;
    uint64_t stat_rx_dropped;
    uint64_t stat_blk_reads, stat_blk_writes, stat_blk_flush;
    uint64_t stat_blk_errors, stat_blk_bytes;
};

static int blk_process_avail(virtio_mmio *v, struct virtio_queue *q);

/* ---------------- GPA 访问（设备 DMA 语义，绕过 MMU） ---------------- */
static int g_wr8(virtio_mmio *v, uint64_t pa, uint8_t val) {
    if (pa + 1 > v->e->memsz) return -1;
    v->e->mem[pa] = val;
    return 0;
}
static int g_rd16(const virtio_mmio *v, uint64_t pa, uint16_t *out) {
    if (pa + 2 > v->e->memsz) return -1;
    *out = (uint16_t)(v->e->mem[pa] | (v->e->mem[pa + 1] << 8));
    return 0;
}
static int g_wr16(virtio_mmio *v, uint64_t pa, uint16_t val) {
    if (pa + 2 > v->e->memsz) return -1;
    v->e->mem[pa] = (uint8_t)val;
    v->e->mem[pa + 1] = (uint8_t)(val >> 8);
    return 0;
}
static int g_wr32(virtio_mmio *v, uint64_t pa, uint32_t val) {
    if (pa + 4 > v->e->memsz) return -1;
    for (int i = 0; i < 4; i++) v->e->mem[pa + i] = (uint8_t)(val >> (8 * i));
    return 0;
}

/* 描述符读取：desc[d] = {u64 addr, u32 len, u16 flags, u16 next} */
static int g_rd_desc(const virtio_mmio *v, uint64_t da, uint16_t d,
                     uint64_t *addr, uint32_t *len, uint16_t *flags,
                     uint16_t *next) {
    if (da + ((uint64_t)d + 1) * 16 > v->e->memsz) return -1;
    const uint8_t *p = v->e->mem + da + (uint64_t)d * 16;
    uint64_t a = 0;
    for (int i = 0; i < 8; i++) a |= (uint64_t)p[i] << (8 * i);
    uint32_t l = 0;
    for (int i = 0; i < 4; i++) l |= (uint32_t)p[8 + i] << (8 * i);
    uint16_t f = (uint16_t)(p[12] | (p[13] << 8));
    uint16_t nx = (uint16_t)(p[14] | (p[15] << 8));
    *addr = a; *len = l; *flags = f; *next = nx;
    return 0;
}

/* ---------------- 中断线 ---------------- */
static void vm_irq_level(virtio_mmio *v, int level) {
    if (v->irq_fn) v->irq_fn(v->irq_user, v->irq, level);
}
static void vm_raise_used(virtio_mmio *v) {
    v->isr |= VM_ISR_USED_RING;
    vm_irq_level(v, 1);
}

/* ---------------- virtqueue 辅助 ---------------- */
static void vq_reset(struct virtio_queue *q) {
    q->ready = 0;
    q->last_avail = 0;
    q->post_head = q->post_tail = 0;
    q->desc = q->avail = q->used = 0;
}

static uint32_t vq_post_count(const struct virtio_queue *q) {
    return (uint32_t)((q->post_tail - q->post_head) & (q->num - 1));
}

/* TX：把 head 链拼进 buf（容量 sizeof buf），返回总字节数 */
static void vq_gather_tx(virtio_mmio *v, struct virtio_queue *q,
                         uint16_t head, uint8_t *buf, uint32_t *total) {
    uint16_t d = head;
    uint32_t off = 0;
    for (int n = 0; n < VM_MAX_DESC_CHAIN; n++) {
        uint64_t addr; uint32_t len; uint16_t flags, next;
        if (g_rd_desc(v, q->desc, d, &addr, &len, &flags, &next) != 0) break;
        if (addr + len > v->e->memsz) { v->stat_rx_dropped++; break; }
        uint32_t room = VNET_MAX_FRAME + VNET_HDR_LEN - off;
        uint32_t ncpy = len > room ? room : len;
        if (ncpy) memcpy(buf + off, v->e->mem + addr, ncpy);
        off += ncpy;
        if (!(flags & VRING_DESC_F_NEXT)) break;
        d = next;
    }
    *total = off;
}

/* RX：head 链可容纳的写入字节数（仅 WRITE 描述符） */
static uint32_t vq_chain_cap(virtio_mmio *v, struct virtio_queue *q,
                             uint16_t head) {
    uint32_t cap = 0;
    uint16_t d = head;
    for (int n = 0; n < VM_MAX_DESC_CHAIN; n++) {
        uint64_t addr; uint32_t len; uint16_t flags, next;
        if (g_rd_desc(v, q->desc, d, &addr, &len, &flags, &next) != 0) break;
        if (flags & VRING_DESC_F_WRITE) {
            if (cap + len > VNET_MAX_FRAME) cap = VNET_MAX_FRAME;
            else cap += len;
        }
        if (!(flags & VRING_DESC_F_NEXT)) break;
        d = next;
    }
    return cap;
}

/* 把一帧写入 RX head 链，返回实际写入字节数 */
static uint32_t vq_deliver_rx(virtio_mmio *v, struct virtio_queue *q,
                              uint16_t head, const uint8_t *pkt, size_t len) {
    uint16_t d = head;
    size_t off = 0;
    for (int n = 0; n < VM_MAX_DESC_CHAIN && off < len; n++) {
        uint64_t addr; uint32_t dlen; uint16_t flags, next;
        if (g_rd_desc(v, q->desc, d, &addr, &dlen, &flags, &next) != 0) break;
        if (!(flags & VRING_DESC_F_WRITE)) {
            if (!(flags & VRING_DESC_F_NEXT)) break;
            d = next;
            continue;
        }
        uint32_t ncpy = dlen > len - off ? (uint32_t)(len - off) : dlen;
        if (addr + ncpy > v->e->memsz) break;
        memcpy(v->e->mem + addr, pkt + off, ncpy);
        off += ncpy;
        if (!(flags & VRING_DESC_F_NEXT)) break;
        d = next;
    }
    return (uint32_t)off;
}

/* used ring 追加一条并拉高中断 */
static void vq_used_add(virtio_mmio *v, struct virtio_queue *q,
                        uint16_t head, uint32_t written) {
    if (!q->used || q->num == 0) return;
    uint16_t idx = 0;
    if (g_rd16(v, q->used + 2, &idx) != 0) return;
    uint64_t ent = q->used + 4 + (uint64_t)(idx % q->num) * 8;
    g_wr32(v, ent, head);
    g_wr32(v, ent + 4, written);
    g_wr16(v, q->used + 2, (uint16_t)(idx + 1));
    vm_raise_used(v);
}

/* ---------------- virtio-blk（波17：REQ_READ/WRITE/FLUSH） ----------------
 *
 * 请求链（OASIS virtio 1.2 §5.2 / Linux virtio_blk）：
 *   desc0 = 16B header{le32 type, le32 reserved/priority, le64 sector}（设备读）
 *   desc1.. = 数据段（IN：设备写 WRITE；OUT：设备读 非 WRITE）
 *   descN = 1B status（设备写，必须 WRITE）
 * 后端为宿主 raw image：pread/pwrite 定位读写（同一 fd 上位置 I/O 线程安全，
 * 每次请求直落宿主页缓存，guest DMA 拷贝与磁盘内容天然一致）。 */
struct blk_desc { uint64_t addr; uint32_t len; uint16_t flags; };

static uint32_t rd_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint64_t rd_le64(const uint8_t *p) {
    uint64_t x = 0;
    for (int i = 0; i < 8; i++) x |= (uint64_t)p[i] << (8 * i);
    return x;
}

static void blk_fill_config(virtio_mmio *v) {
    uint8_t *c = v->config;
    memset(c, 0, VM_CONFIG_MAX);
    for (int i = 0; i < 8; i++)
        c[i] = (uint8_t)(v->blk_capacity >> (8 * i));
    uint32_t f32;
    f32 = 128; for (int i = 0; i < 4; i++) c[8 + i]  = (uint8_t)(f32 >> (8*i));  /* size_max */
    f32 = 128; for (int i = 0; i < 4; i++) c[12 + i] = (uint8_t)(f32 >> (8*i));  /* seg_max  */
    f32 = VBLK_SECTOR_SZ;
             for (int i = 0; i < 4; i++) c[20 + i] = (uint8_t)(f32 >> (8*i));  /* blk_size  */
    v->config_len = VBLK_CONFIG_LEN;
}

/* 展开描述符链；越界/超长返回 -1 */
static int blk_collect(const virtio_mmio *v, const struct virtio_queue *q,
                       uint16_t head, struct blk_desc *ds, int max, int *out_n) {
    uint16_t d = head;
    int n = 0;
    for (int i = 0; i < VBLK_MAX_CHAIN; i++) {
        if (n >= max) return -1;
        uint64_t addr; uint32_t len; uint16_t flags, next;
        if (g_rd_desc(v, q->desc, d, &addr, &len, &flags, &next) != 0) return -1;
        if (addr >= v->e->memsz || len > v->e->memsz - addr) return -1;
        ds[n].addr = addr; ds[n].len = len; ds[n].flags = flags;
        n++;
        if (!(flags & VRING_DESC_F_NEXT)) break;
        d = next;
    }
    *out_n = n;
    return 0;
}

/* 把 buf 顺序写入数据描述符（仅 WRITE 标志段），返回实际写入字节 */
static uint32_t blk_copy_to_guest(virtio_mmio *v, const struct blk_desc *ds,
                                  int a, int b, const uint8_t *buf,
                                  uint32_t total) {
    uint32_t off = 0;
    for (int i = a; i < b && off < total; i++) {
        if (!(ds[i].flags & VRING_DESC_F_WRITE)) continue;
        uint32_t n = ds[i].len;
        if (n > total - off) n = total - off;
        if (n) {
            if (ds[i].addr + n > v->e->memsz) break;
            memcpy(v->e->mem + ds[i].addr, buf + off, n);
            off += n;
        }
    }
    return off;
}

/* 从数据描述符（仅非 WRITE 段）顺序收集到 buf，返回实际收集字节 */
static uint32_t blk_copy_from_guest(virtio_mmio *v, const struct blk_desc *ds,
                                    int a, int b, uint8_t *buf,
                                    uint32_t cap) {
    uint32_t off = 0;
    for (int i = a; i < b && off < cap; i++) {
        if (ds[i].flags & VRING_DESC_F_WRITE) continue;
        uint32_t n = ds[i].len;
        if (n > cap - off) n = cap - off;
        if (n) {
            if (ds[i].addr + n > v->e->memsz) break;
            memcpy(buf + off, v->e->mem + ds[i].addr, n);
            off += n;
        }
    }
    return off;
}

/* 处理一个 blk 请求，返回 used ring 的 written 值（IN=数据字节，其余 0） */
static uint32_t blk_submit(virtio_mmio *v, struct virtio_queue *q,
                           uint16_t head) {
    struct blk_desc ds[VBLK_MAX_CHAIN];
    int n = 0;
    if (blk_collect(v, q, head, ds, VBLK_MAX_CHAIN, &n) != 0 || n < 2) {
        v->stat_blk_errors++;
        return 0;
    }
    /* header 必须是可读段且至少 16B */
    if (ds[0].len < 16 || (ds[0].flags & VRING_DESC_F_WRITE)) {
        v->stat_blk_errors++;
        return 0;
    }
    const uint8_t *hdr = v->e->mem + ds[0].addr;
    uint32_t type = rd_le32(hdr);
    uint64_t sector = rd_le64(hdr + 8);

    int last = n - 1;
    int has_status = (ds[last].flags & VRING_DESC_F_WRITE) && ds[last].len == 1;
    int dstart = 1, dend = has_status ? n - 1 : n;
    uint8_t status = VBLK_S_IOERR;

    if (type == VBLK_T_FLUSH) {
        if (v->blk_fd >= 0 && fdatasync(v->blk_fd) == 0) status = VBLK_S_OK;
        v->stat_blk_flush++;
        if (status == VBLK_S_OK) goto done;
        v->stat_blk_errors++;
        goto done;
    }
    if (type != VBLK_T_IN && type != VBLK_T_OUT) {
        status = VBLK_S_UNSUPP;
        v->stat_blk_errors++;
        goto done;
    }

    uint64_t want = 0;
    for (int i = dstart; i < dend; i++) {
        int writable = (ds[i].flags & VRING_DESC_F_WRITE) != 0;
        if ((type == VBLK_T_IN && writable) ||
            (type == VBLK_T_OUT && !writable))
            want += ds[i].len;
    }
    if (want > VBLK_MAX_DATA) {
        v->stat_blk_errors++;
        goto done;
    }
    if (v->blk_fd < 0) {           /* 无后端镜像 */
        v->stat_blk_errors++;
        goto done;
    }
    if (type == VBLK_T_IN) {
        uint8_t *buf = (uint8_t *)malloc(want ? want : 1);
        if (!buf) { v->stat_blk_errors++; goto done; }
        ssize_t got = pread(v->blk_fd, buf, want,
                            (off_t)sector * VBLK_SECTOR_SZ);
        if (got == (ssize_t)want) {
            uint32_t put = blk_copy_to_guest(v, ds, dstart, dend, buf,
                                             (uint32_t)want);
            status = (put == want) ? VBLK_S_OK : VBLK_S_IOERR;
            v->stat_blk_bytes += put;
            v->stat_blk_reads++;
        } else {
            v->stat_blk_errors++;
        }
        free(buf);
    } else {
        uint8_t *buf = (uint8_t *)malloc(want ? want : 1);
        if (!buf) { v->stat_blk_errors++; goto done; }
        uint32_t got = blk_copy_from_guest(v, ds, dstart, dend, buf,
                                           (uint32_t)want);
        if (got == want &&
            pwrite(v->blk_fd, buf, want,
                   (off_t)sector * VBLK_SECTOR_SZ) == (ssize_t)want) {
            status = VBLK_S_OK;
            v->stat_blk_bytes += want;
            v->stat_blk_writes++;
        } else {
            v->stat_blk_errors++;
        }
        free(buf);
    }

done:
    if (has_status) g_wr8(v, ds[last].addr, status);
    return (type == VBLK_T_IN && status == VBLK_S_OK) ?
           (uint32_t)want : 0;
}

static int blk_process_avail(virtio_mmio *v, struct virtio_queue *q) {
    uint16_t idx = 0;
    if (g_rd16(v, q->avail + 2, &idx) != 0) return -1;
    while (q->last_avail != idx) {
        uint16_t ring_slot = q->last_avail % q->num;
        uint16_t head = 0;
        if (g_rd16(v, q->avail + 4 + 2 * ring_slot, &head) != 0) break;
        uint32_t written = blk_submit(v, q, head);
        if (armemu_diag_on())
            fprintf(stderr, "[blk] head=%u type/last used=%u\n", head, written);
        vq_used_add(v, q, head, written);
        q->last_avail++;
    }
    return 0;
}

/* 处理 avail ring 中新到的条目（TX 发送 / RX 记录空缓冲） */
static void vq_process_avail(virtio_mmio *v, int qi) {
    struct virtio_queue *q = &v->q[qi];
    if (!q->ready || !q->avail || q->num == 0) return;
    if (v->dev_id == VM_DEVICE_ID_BLK) { blk_process_avail(v, q); return; }
    uint16_t idx = 0;
    if (g_rd16(v, q->avail + 2, &idx) != 0) return;
    while (q->last_avail != idx) {
        uint16_t ring_slot = q->last_avail % q->num;
        uint16_t head = 0;
        if (g_rd16(v, q->avail + 4 + 2 * ring_slot, &head) != 0) break;
        if (qi == 1) {
            uint8_t buf[VNET_MAX_FRAME + VNET_HDR_LEN];
            uint32_t total = 0;
            vq_gather_tx(v, q, head, buf, &total);
            if (armemu_diag_on()) {
                static int n_tx = 0;
                if (n_tx < 12) {
                    uint64_t da = 0; uint32_t dl = 0; uint16_t df = 0, dn = 0;
                    g_rd_desc(v, q->desc, head, &da, &dl, &df, &dn);
                    fprintf(stderr,
                            "[tx %d] last_avail=%u idx=%u head=%u desc0=%llx/%u f=%u nxt=%u total=%u\n",
                            n_tx, q->last_avail, idx, head,
                            (unsigned long long)da, dl, df, dn, total);
                }
                n_tx++;
            }
            if (total > VNET_HDR_LEN) {
                if (armemu_diag_on()) {
                    fprintf(stderr, "[txframe] len=%u bytes=",
                            total - VNET_HDR_LEN);
                    int nb = total - VNET_HDR_LEN;
                    if (nb > 32) nb = 32;
                    for (int bi = 0; bi < nb; bi++)
                        fprintf(stderr, "%02x", buf[VNET_HDR_LEN + bi]);
                    fprintf(stderr, "\n");
                }
                if (v->be)
                    virtio_net_backend_send(v->be, buf + VNET_HDR_LEN,
                                            total - VNET_HDR_LEN);
                v->stat_tx_frames++;
                v->stat_tx_bytes += total - VNET_HDR_LEN;
            }
            /* TX 完成：回写 used ring（len 恒 0，Linux 据此回收 skb） */
            vq_used_add(v, q, head, 0);
        } else {
            uint32_t cap = vq_chain_cap(v, q, head);
            if (vq_post_count(q) < q->num - 1) {
                q->post_q[q->post_tail % q->num] = head;
                q->post_cap[q->post_tail % q->num] = cap;
                q->post_tail++;
            } else {
                v->stat_rx_dropped++;   /* posting 溢出，丢弃本次 */
            }
        }
        q->last_avail++;
    }
}

/* ---------------- 待注入帧队列 ---------------- */
int virtio_mmio_net_rx(virtio_mmio *v, const uint8_t *pkt, size_t len) {
    if (!v || !pkt || len < VNET_HDR_LEN + 14 ||
        len > (size_t)VNET_MAX_FRAME + VNET_HDR_LEN) {
        if (v) v->stat_rx_dropped++;
        return -1;
    }
    struct virtio_queue *q = &v->q[0];
    if (q->ready && vq_post_count(q) > 0) {
        uint16_t head = q->post_q[q->post_head % q->num];
        q->post_head++;
        uint32_t wlen = vq_deliver_rx(v, q, head, pkt, len);
        if (armemu_diag_on())
            fprintf(stderr, "[rx deliv] head=%u len=%zu written=%u\n",
                    head, len, wlen);
        vq_used_add(v, q, head, wlen);
        v->stat_rx_frames++;
        v->stat_rx_bytes += wlen;
        return 0;
    }
    if (v->rxq_count >= VNET_RX_PENDING_MAX) { v->stat_rx_dropped++; return -1; }
    uint8_t *cp = (uint8_t *)malloc(len);
    if (!cp) { v->stat_rx_dropped++; return -1; }
    memcpy(cp, pkt, len);
    int slot = v->rxq_tail;
    v->rxq[slot].data = cp;
    v->rxq[slot].len = (uint16_t)len;
    v->rxq_tail = (v->rxq_tail + 1) % VNET_RX_PENDING_MAX;
    v->rxq_count++;
    return 0;
}

void virtio_mmio_tick(virtio_mmio *v) {
    if (!v) return;
    while (v->rxq_count > 0 && v->q[0].ready && vq_post_count(&v->q[0]) > 0) {
        struct rx_frame *f = &v->rxq[v->rxq_head];
        uint16_t head = v->q[0].post_q[v->q[0].post_head % v->q[0].num];
        v->q[0].post_head++;
        uint32_t wlen = vq_deliver_rx(v, &v->q[0], head, f->data, f->len);
        if (armemu_diag_on())
            fprintf(stderr, "[rx tick] head=%u len=%u written=%u\n",
                    head, f->len, wlen);
        free(f->data);
        f->data = NULL;
        v->rxq_head = (v->rxq_head + 1) % VNET_RX_PENDING_MAX;
        v->rxq_count--;
        vq_used_add(v, &v->q[0], head, wlen);
        v->stat_rx_frames++;
        v->stat_rx_bytes += wlen;
    }
}

/* ---------------- 状态机 ---------------- */
static void vm_write_status(virtio_mmio *v, uint8_t val) {
    if (val == 0) {
        memset(v->drv_features, 0, sizeof v->drv_features);
        v->features_sel = v->drv_sel = 0;
        v->status = 0;
        v->isr = 0;
        for (int i = 0; i < v->num_queues; i++) vq_reset(&v->q[i]);
        for (int i = 0; i < v->rxq_count; i++)
            free(v->rxq[(v->rxq_head + i) % VNET_RX_PENDING_MAX].data);
        v->rxq_head = v->rxq_tail = v->rxq_count = 0;
        vm_irq_level(v, 0);
        return;
    }
    v->status |= (uint8_t)(val & ~(VM_STATUS_FAILED));
    if (val & VM_STATUS_FAILED) v->status |= VM_STATUS_FAILED;
    if (val & VM_STATUS_FEATURES_OK) {
        int ok = 1;
        for (int w = 0; w < 2; w++)
            if (v->drv_features[w] & ~v->dev_features[w]) ok = 0;
        if (ok) v->status |= VM_STATUS_FEATURES_OK;
        else {
            v->status &= ~(uint8_t)VM_STATUS_FEATURES_OK;
            v->status |= VM_STATUS_FAILED;
        }
    }
}

/* ---------------- MMIO 回调 ---------------- */
static int vm_rd(uint64_t off, int bytes, uint64_t *val, void *user) {
    virtio_mmio *v = (virtio_mmio *)user;
    struct virtio_queue *q = &v->q[v->cur_q];
    (void)bytes;
    if (off >= VM_REG_CONFIG) {
        uint64_t ci = off - VM_REG_CONFIG;
        /* virtio_mmio vm_get_config 可能按 1/2/4/8B 读（readb/w/l），
         * 必须按 bytes 小端拼装；旧实现只回首字节致 blk_size 读成 0。 */
        uint64_t cv = 0;
        int nb = bytes > 8 ? 8 : bytes;
        for (int i = 0; i < nb; i++) {
            uint64_t b = (ci + i < v->config_len) ? v->config[ci + i] : 0;
            cv |= b << (8 * i);
        }
        if (armemu_diag_on()) {
            static int n_vcfg = 0;
            if (n_vcfg < 32)
                fprintf(stderr, "[vcfg rd %d] off=%llx ci=%llx bytes=%d val=%02llx\n",
                        n_vcfg, (unsigned long long)off,
                        (unsigned long long)ci, bytes,
                        (unsigned long long)cv);
            n_vcfg++;
        }
        *val = cv;
        return 0;
    }
    switch (off) {
        case VM_REG_MAGIC_VALUE:         *val = VM_MAGIC_VALUE; return 0;
        case VM_REG_VERSION:             *val = VM_VERSION_MODERN; return 0;
        case VM_REG_DEVICE_ID:           *val = v->dev_id; return 0;
        case VM_REG_VENDOR_ID:           *val = VM_VENDOR_ID_QEMU; return 0;
        case VM_REG_DEVICE_FEATURES: {
            uint64_t fv = v->dev_features[v->features_sel & 1];
            if (armemu_diag_on()) {
                static int n_df = 0;
                if (n_df < 16)
                    fprintf(stderr, "[vfeat rd %d] sel=%u val=%llx\n",
                            n_df, v->features_sel, (unsigned long long)fv);
                n_df++;
            }
            *val = fv;
            return 0;
        }
        case VM_REG_DEVICE_FEATURES_SEL: *val = v->features_sel; return 0;
        case VM_REG_DRIVER_FEATURES:     *val = v->drv_features[v->drv_sel & 1]; return 0;
        case VM_REG_DRIVER_FEATURES_SEL: *val = v->drv_sel; return 0;
        case VM_REG_QUEUE_SEL:           *val = v->cur_q; return 0;
        case VM_REG_QUEUE_NUM_MAX:       *val = q->num_max; return 0;
        case VM_REG_QUEUE_NUM:           *val = q->num; return 0;
        case VM_REG_QUEUE_READY:         *val = q->ready; return 0;
        case VM_REG_QUEUE_DESC_LOW:      *val = (uint32_t)q->desc; return 0;
        case VM_REG_QUEUE_DESC_HIGH:     *val = (uint32_t)(q->desc >> 32); return 0;
        case VM_REG_QUEUE_AVAIL_LOW:     *val = (uint32_t)q->avail; return 0;
        case VM_REG_QUEUE_AVAIL_HIGH:    *val = (uint32_t)(q->avail >> 32); return 0;
        case VM_REG_QUEUE_USED_LOW:      *val = (uint32_t)q->used; return 0;
        case VM_REG_QUEUE_USED_HIGH:     *val = (uint32_t)(q->used >> 32); return 0;
        case VM_REG_INTERRUPT_STATUS: {
            if (armemu_diag_on()) {
                static int n_isr = 0;
                if (n_isr < 16)
                    fprintf(stderr, "[isr rd %d] val=%u\n", n_isr, v->isr);
                n_isr++;
            }
            *val = v->isr;
            v->isr = 0;                 /* QEMU 语义：读即清 */
            vm_irq_level(v, 0);
            return 0;
        }
        case VM_REG_STATUS:              *val = v->status; return 0;
        case VM_REG_CONFIG_GENERATION:   *val = 0; return 0;
        default:                         *val = 0; return 0;
    }
}

static int vm_wr(uint64_t off, int bytes, uint64_t val, void *user) {
    virtio_mmio *v = (virtio_mmio *)user;
    (void)bytes;
    if (off >= VM_REG_CONFIG) return 0;    /* net config 只读 */
    switch (off) {
        case VM_REG_DEVICE_FEATURES_SEL: v->features_sel = (uint32_t)val; return 0;
        case VM_REG_DRIVER_FEATURES_SEL: v->drv_sel = (uint32_t)val; return 0;
        case VM_REG_DRIVER_FEATURES:
            v->drv_features[v->drv_sel & 1] = (uint32_t)val;
            if (armemu_diag_on())
                fprintf(stderr, "[vfeat wr] drv sel=%u val=%llx\n",
                        v->drv_sel, (unsigned long long)(uint32_t)val);
            return 0;
        case VM_REG_QUEUE_SEL:
            if (val < v->num_queues) {
                v->cur_q = (uint32_t)val;
                if (armemu_diag_on())
                    fprintf(stderr, "[vq sel] q=%llu\n",
                            (unsigned long long)val);
            }
            return 0;
        case VM_REG_QUEUE_NUM: {
            struct virtio_queue *q = &v->q[v->cur_q];
            uint32_t n = (uint32_t)val;
            if (n == 0 || n > VM_QUEUE_NUM_MAX || (n & (n - 1))) return 0;
            q->num = n;
            if (armemu_diag_on())
                fprintf(stderr, "[vq num] q=%u num=%u\n", v->cur_q, n);
            return 0;
        }
        case VM_REG_QUEUE_READY: {
            struct virtio_queue *q = &v->q[v->cur_q];
            if (armemu_diag_on())
                fprintf(stderr, "[vq ready] q=%u val=%llu\n",
                        v->cur_q, (unsigned long long)val);
            if (val & 1) {
                q->ready = 1;
                q->last_avail = 0;
                q->post_head = q->post_tail = 0;
            } else {
                vq_reset(q);
            }
            return 0;
        }
        case VM_REG_QUEUE_NOTIFY: {
            uint32_t qi = (uint32_t)val;
            if (armemu_diag_on()) {
                static int n_notify = 0;
                if (n_notify < 24)
                    fprintf(stderr, "[vq notify %d] q=%u\n", n_notify, qi);
                n_notify++;
            }
            if (qi < v->num_queues) {
                if (armemu_diag_on()) {
                    struct virtio_queue *qq = &v->q[qi];
                    uint16_t idr = 0;
                    if (qq->avail) g_rd16(v, qq->avail + 2, &idr);
                    fprintf(stderr,
                            "[notify] qi=%u ready=%u num=%u desc=%llx avail=%llx "
                            "used=%llx last_avail=%u avail_idx=%u\n",
                            qi, qq->ready, qq->num,
                            (unsigned long long)qq->desc,
                            (unsigned long long)qq->avail,
                            (unsigned long long)qq->used,
                            qq->last_avail, idr);
                }
                vq_process_avail(v, (int)qi);
                virtio_mmio_tick(v);
            }
            return 0;
        }
        case VM_REG_INTERRUPT_ACK:
            v->isr &= ~(uint8_t)val;
            vm_irq_level(v, v->isr ? 1 : 0);
            return 0;
        case VM_REG_STATUS:
            if (armemu_diag_on())
                fprintf(stderr, "[vstatus wr] val=%llx old=%llx\n",
                        (unsigned long long)val, (unsigned long long)v->status);
            vm_write_status(v, (uint8_t)val);
            return 0;
        case VM_REG_QUEUE_DESC_LOW: {
            struct virtio_queue *q = &v->q[v->cur_q];
            q->desc = (q->desc & 0xFFFFFFFF00000000ull) | (uint32_t)val;
            if (armemu_diag_on()) fprintf(stderr, "[addr wr] off=dlow q=%u val=%llx\n", v->cur_q, (unsigned long long)(uint32_t)val);
            return 0;
        }
        case VM_REG_QUEUE_DESC_HIGH: {
            struct virtio_queue *q = &v->q[v->cur_q];
            q->desc = (q->desc & 0xFFFFFFFFull) | ((uint64_t)(uint32_t)val << 32); return 0;
        }
        case VM_REG_QUEUE_AVAIL_LOW: {
            struct virtio_queue *q = &v->q[v->cur_q];
            q->avail = (q->avail & 0xFFFFFFFF00000000ull) | (uint32_t)val;
            if (armemu_diag_on()) fprintf(stderr, "[addr wr] off=alow q=%u val=%llx\n", v->cur_q, (unsigned long long)(uint32_t)val);
            return 0;
        }
        case VM_REG_QUEUE_AVAIL_HIGH: {
            struct virtio_queue *q = &v->q[v->cur_q];
            q->avail = (q->avail & 0xFFFFFFFFull) | ((uint64_t)(uint32_t)val << 32); return 0;
        }
        case VM_REG_QUEUE_USED_LOW: {
            struct virtio_queue *q = &v->q[v->cur_q];
            q->used = (q->used & 0xFFFFFFFF00000000ull) | (uint32_t)val; return 0;
        }
        case VM_REG_QUEUE_USED_HIGH: {
            struct virtio_queue *q = &v->q[v->cur_q];
            q->used = (q->used & 0xFFFFFFFFull) | ((uint64_t)(uint32_t)val << 32); return 0;
        }
        default: return 0;
    }
}

/* ---------------- 生命周期 ---------------- */
static virtio_mmio *vm_new(emu64 *e, uint64_t base, int irq,
                           virtio_irq_fn irq_fn, void *irq_user) {
    if (!e) return NULL;
    virtio_mmio *v = (virtio_mmio *)calloc(1, sizeof(*v));
    if (!v) return NULL;
    v->e = e;
    v->base = base;
    v->irq = irq;
    v->irq_fn = irq_fn;
    v->irq_user = irq_user;
    v->blk_fd = -1;
    for (int i = 0; i < VNET_NUM_QUEUES; i++) {
        v->q[i].num_max = VM_QUEUE_NUM_MAX;
        vq_reset(&v->q[i]);
    }
    emu64_add_mmio(e, base, base + VM_SLOT_SIZE, vm_rd, vm_wr, v);
    return v;
}

virtio_mmio *virtio_mmio_net_new(emu64 *e, uint64_t base, int irq,
                                 virtio_irq_fn irq_fn, void *irq_user) {
    virtio_mmio *v = vm_new(e, base, irq, irq_fn, irq_user);
    if (!v) return NULL;
    v->dev_id = VM_DEVICE_ID_NET;
    v->num_queues = VNET_NUM_QUEUES;
    v->config_len = VNET_CONFIG_LEN;
    v->dev_features[0] = (1u << VNET_F_MAC) | (1u << VNET_F_STATUS);
    v->dev_features[1] = (1u << (VIRTIO_F_VERSION_1 - 32));
    return v;
}

virtio_mmio *virtio_mmio_blk_new(emu64 *e, uint64_t base, int irq,
                                 virtio_irq_fn irq_fn, void *irq_user,
                                 const char *path) {
    virtio_mmio *v = vm_new(e, base, irq, irq_fn, irq_user);
    if (!v) return NULL;
    v->dev_id = VM_DEVICE_ID_BLK;
    v->num_queues = VBLK_NUM_QUEUES;
    v->dev_features[0] = (1u << VBLK_F_SEG_MAX) |
                         (1u << VBLK_F_BLK_SIZE) |
                         (1u << VBLK_F_FLUSH);
    v->dev_features[1] = (1u << (VIRTIO_F_VERSION_1 - 32));
    blk_fill_config(v);
    if (path && virtio_mmio_blk_set_backend(v, path) != 0) {
        if (armemu_diag_on())
            fprintf(stderr, "[blk] 后端打开失败: %s（capacity=0）\n", path);
    }
    return v;
}

int virtio_mmio_blk_set_backend(virtio_mmio *v, const char *path) {
    if (!v || v->dev_id != VM_DEVICE_ID_BLK || !path) return -1;
    int fd = open(path, O_RDWR);
    if (fd < 0) fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    off_t sz = lseek(fd, 0, SEEK_END);
    if (sz < 0) { close(fd); return -1; }
    if (v->blk_fd >= 0) close(v->blk_fd);
    v->blk_fd = fd;
    v->blk_capacity = (uint64_t)sz / VBLK_SECTOR_SZ;
    blk_fill_config(v);
    return 0;
}

void virtio_mmio_set_backend(virtio_mmio *v, virtio_net_backend *be) {
    if (v) v->be = be;
}

void virtio_mmio_net_set_config(virtio_mmio *v, const uint8_t mac[6],
                                uint16_t status) {
    if (!v) return;
    memcpy(v->config, mac, VNET_MAC_LEN);
    v->config[VNET_MAC_LEN] = (uint8_t)status;
    v->config[VNET_MAC_LEN + 1] = (uint8_t)(status >> 8);
}

void virtio_mmio_free(virtio_mmio *v) {
    if (!v) return;
    for (int i = 0; i < v->rxq_count; i++)
        free(v->rxq[(v->rxq_head + i) % VNET_RX_PENDING_MAX].data);
    if (v->blk_fd >= 0) close(v->blk_fd);
    free(v);
}

int virtio_mmio_dbg(virtio_mmio *v, const char *name, uint64_t *out) {
    if (!v || !name || !out) return -1;
    if (!strcmp(name, "status"))          { *out = v->status; return 0; }
    if (!strcmp(name, "isr"))             { *out = v->isr; return 0; }
    if (!strcmp(name, "drv_features0"))   { *out = v->drv_features[0]; return 0; }
    if (!strcmp(name, "drv_features1"))   { *out = v->drv_features[1]; return 0; }
    if (!strcmp(name, "tx_frames"))       { *out = v->stat_tx_frames; return 0; }
    if (!strcmp(name, "tx_bytes"))        { *out = v->stat_tx_bytes; return 0; }
    if (!strcmp(name, "rx_frames"))       { *out = v->stat_rx_frames; return 0; }
    if (!strcmp(name, "rx_bytes"))        { *out = v->stat_rx_bytes; return 0; }
    if (!strcmp(name, "rx_dropped"))      { *out = v->stat_rx_dropped; return 0; }
    if (!strcmp(name, "rx_pending"))      { *out = (uint64_t)v->rxq_count; return 0; }
    if (!strcmp(name, "blk_reads"))       { *out = v->stat_blk_reads; return 0; }
    if (!strcmp(name, "blk_writes"))      { *out = v->stat_blk_writes; return 0; }
    if (!strcmp(name, "blk_flush"))       { *out = v->stat_blk_flush; return 0; }
    if (!strcmp(name, "blk_errors"))      { *out = v->stat_blk_errors; return 0; }
    if (!strcmp(name, "blk_bytes"))       { *out = v->stat_blk_bytes; return 0; }
    if (!strcmp(name, "capacity"))        { *out = v->blk_capacity; return 0; }
    if (!strcmp(name, "blk_size"))        { *out = v->config_len ? rd_le32(v->config + 20) : 0; return 0; }
    if (!strcmp(name, "fd"))              { *out = (uint64_t)(v->blk_fd >= 0 ? 1 : 0); return 0; }
    if (!strncmp(name, "q", 1)) {
        int qi = atoi(name + 1);
        if (qi < 0 || qi >= v->num_queues) return -1;
        const char *f = name + 1;
        while (*f >= '0' && *f <= '9') f++;
        if (*f == '.') f++;
        struct virtio_queue *q = &v->q[qi];
        if (!strcmp(f, "ready"))        { *out = q->ready; return 0; }
        if (!strcmp(f, "num"))          { *out = q->num; return 0; }
        if (!strcmp(f, "last_avail"))   { *out = q->last_avail; return 0; }
        if (!strcmp(f, "post_count"))   { *out = vq_post_count(q); return 0; }
        if (!strcmp(f, "desc"))         { *out = q->desc; return 0; }
        if (!strcmp(f, "avail"))        { *out = q->avail; return 0; }
        if (!strcmp(f, "used"))         { *out = q->used; return 0; }
    }
    return -1;
}
