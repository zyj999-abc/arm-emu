#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
/* virtio_net.c — arm-emu 宿主用户态 NIC/NAT 后端（波10）
 *
 * 方案（docs/design/devices.md §2.3 选 D「UDP 隧道」的等价用户态实现）：
 * 以太网帧在宿主进程内的虚拟 NIC 终结，由后端用普通 AF_INET socket
 * （无 root、无 TAP/raw）承担 ARP 代理 / ICMP 代答 / UDP NAT / TCP 中继。
 *
 * 封装与边界（明确标注）：
 *  - guest 帧 = 标准 Ethernet II + IPv4；不引入额外隧道头（进程内直传，
 *    免去了 emulator↔backend 的 UDP 封装；对外只出现宿主 socket）。
 *  - 出站 UDP：宿主 socket 代发，回程按流改写 dst IP/port 后注入 guest。
 *  - 入站 UDP：不支持从宿主主动注入（无映射监听），仅按会话回程。
 *  - 出站 TCP：宿主代连 + 双向字节泵 + guest 侧最小 TCP 状态机
 *    （我们自行分配 guest 侧 seq，host 侧序号对 guest 不可见）。
 *  - 入站 TCP：宿主 listen（默认关，listen_port 可配）accept 后向 guest
 *    合成 SYN，等价于「宿主端口 → guest 端口」映射（adb 5555 用）。
 *  - 无法做到：原始 ICMP 出网（ping 外网）、IP 分片重组、DHCP/DNS 代理、
 *    广播/组播上宿主链路层。ICMP echo 仅对 gw_ip(10.0.2.2) 代答。
 */
#include "virtio.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define ETH_HDR_LEN     14
#define ETH_TYPE_IP     0x0800
#define ETH_TYPE_ARP    0x0806

#define IP_PROTO_ICMP   1
#define IP_PROTO_TCP    6
#define IP_PROTO_UDP    17

#define TCP_FLAG_FIN    0x01
#define TCP_FLAG_SYN    0x02
#define TCP_FLAG_RST    0x04
#define TCP_FLAG_PSH    0x08
#define TCP_FLAG_ACK    0x10

#define UDP_FLOW_MAX    32
#define TCP_SESS_MAX    16
#define UDP_RX_BUF      4096
#define TCP_BUF         8192
#define GW_PORT_EPHEMERAL_BASE 20000

#define IP(a, b, c, d)  htonl(((uint32_t)(a) << 24) | ((uint32_t)(b) << 16) | \
                             ((uint32_t)(c) << 8) | (uint32_t)(d))

/* 无 root 下把「发往网关 10.0.2.2 的流量」落到宿主 loopback：
 * 否则 connect/sendto 10.0.2.2 会走容器默认路由出不去。 */
static uint32_t host_dst(uint32_t dst) {
    return dst == IP(10, 0, 2, 2) ? htonl(INADDR_LOOPBACK) : dst;
}

struct udp_flow {
    int used;
    int fd;
    uint32_t gip, pip;
    uint16_t gport, pport;
    uint32_t gen;
};

struct tcp_sess {
    int used;
    int role;               /* 0=guest 客户端（出站），1=宿主客户端（入站） */
    int fd;
    int host_up;            /* 宿主 socket 已 connect/accept 完成 */
    int st;                 /* 0=初始 1=已发 SYN(-ACK) 2=ESTABLISHED 3=本端 FIN 已发 */
    int dead;
    uint32_t gip, pip;
    uint16_t gport, pport;
    uint32_t oisn;          /* 我们对 guest 侧分配的 ISN */
    uint32_t gisn;          /* guest 侧 ISN（收到 SYN/SYN|ACK 后获知） */
    uint32_t gsnd_nxt;      /* 下一发往 guest 的序号 */
    uint32_t grcv_nxt;      /* 期望收到的 guest 序号 */
    uint8_t gtom[TCP_BUF];  /* guest→host 暂存（host 未就绪/EAGAIN） */
    int gtom_len, gtom_off;
};

struct virtio_net_backend {
    virtio_net_cfg cfg;
    virtio_mmio *vdev;

    struct udp_flow udp[UDP_FLOW_MAX];
    uint32_t udp_gen;
    struct tcp_sess tcp[TCP_SESS_MAX];
    uint32_t tcp_port_next;

    int listen_fd;

    uint64_t stat_frames_in, stat_frames_out;
    uint64_t stat_arp_req, stat_arp_reply;
    uint64_t stat_icmp_req, stat_icmp_reply;
    uint64_t stat_udp_tx, stat_udp_rx;
    uint64_t stat_tcp_out, stat_tcp_in;
    uint64_t stat_drop;
};

void virtio_net_cfg_default(virtio_net_cfg *cfg) {
    memset(cfg, 0, sizeof *cfg);
    cfg->guest_mac[0] = 0x52; cfg->guest_mac[1] = 0x54;
    cfg->guest_mac[2] = 0x00; cfg->guest_mac[3] = 0x12;
    cfg->guest_mac[4] = 0x34; cfg->guest_mac[5] = 0x56;
    cfg->gw_mac[0] = 0x52; cfg->gw_mac[1] = 0x54;
    cfg->gw_mac[2] = 0x00; cfg->gw_mac[3] = 0x12;
    cfg->gw_mac[4] = 0x34; cfg->gw_mac[5] = 0x57;
    cfg->gw_ip = IP(10, 0, 2, 2);
    cfg->guest_ip = IP(10, 0, 2, 15);
    cfg->icmp_echo = 1;
    cfg->udp_nat = 1;
    cfg->tcp_relay = 1;
    cfg->listen_port = 0;       /* 入站监听默认关（docs §2.4：按需开启 5555） */
    cfg->target_port = 5555;
}

/* ---------------- 校验和 ---------------- */
static uint32_t csum_sum(const uint8_t *p, size_t n, uint32_t sum) {
    const uint16_t *w = (const uint16_t *)(const void *)p;
    size_t words = n >> 1;
    for (size_t i = 0; i < words; i++) sum += ntohs(w[i]);
    if (n & 1) sum += (uint32_t)((p[n - 1]) << 8);
    while (sum >> 16) sum = (sum & 0xFFFF) + (sum >> 16);
    return sum;
}
static uint16_t csum_finish(uint32_t sum) { return (uint16_t)(~sum & 0xFFFF); }

static uint16_t ip_checksum(const uint8_t *hdr, size_t n) {
    return csum_finish(csum_sum(hdr, n, 0));
}

/* ---------------- 组包 ---------------- */
static size_t build_eth(uint8_t *buf, const uint8_t *dst, const uint8_t *src,
                        uint16_t type) {
    memcpy(buf, dst, 6);
    memcpy(buf + 6, src, 6);
    buf[12] = (uint8_t)(type >> 8);
    buf[13] = (uint8_t)type;
    return ETH_HDR_LEN;
}

static size_t build_ipv4(uint8_t *buf, uint32_t src, uint32_t dst,
                         uint8_t proto, const uint8_t *payload, size_t plen) {
    memset(buf, 0, 20);
    buf[0] = 0x45;
    buf[1] = 0;
    uint16_t total = (uint16_t)(20 + plen);
    buf[2] = (uint8_t)(total >> 8); buf[3] = (uint8_t)total;
    buf[4] = 0; buf[5] = 0;             /* id */
    buf[6] = 0; buf[7] = 0;             /* flags/frag */
    buf[8] = 64;                        /* ttl */
    buf[9] = proto;
    memcpy(buf + 12, &src, 4);
    memcpy(buf + 16, &dst, 4);
    uint16_t ck = ip_checksum(buf, 20);
    buf[10] = (uint8_t)(ck >> 8); buf[11] = (uint8_t)ck;
    if (plen) memcpy(buf + 20, payload, plen);
    return 20 + plen;
}

static size_t build_udp(uint8_t *buf, uint16_t sport, uint16_t dport,
                        const uint8_t *payload, size_t plen) {
    uint16_t ulen = (uint16_t)(8 + plen);
    buf[0] = (uint8_t)(sport >> 8); buf[1] = (uint8_t)sport;
    buf[2] = (uint8_t)(dport >> 8); buf[3] = (uint8_t)dport;
    buf[4] = (uint8_t)(ulen >> 8);  buf[5] = (uint8_t)ulen;
    buf[6] = 0; buf[7] = 0;         /* checksum 0 = 不校验（IPv4 合法） */
    if (plen) memcpy(buf + 8, payload, plen);
    return ulen;
}

/* TCP 段：含伪首部校验和（plen 为载荷） */
static size_t build_tcp(uint8_t *buf, uint32_t src, uint32_t dst,
                        uint16_t sport, uint16_t dport, uint32_t seq,
                        uint32_t ack, uint8_t flags, const uint8_t *payload,
                        size_t plen) {
    memset(buf, 0, 20);
    buf[0] = (uint8_t)(sport >> 8); buf[1] = (uint8_t)sport;
    buf[2] = (uint8_t)(dport >> 8); buf[3] = (uint8_t)dport;
    buf[4] = (uint8_t)(seq >> 24); buf[5] = (uint8_t)(seq >> 16);
    buf[6] = (uint8_t)(seq >> 8);  buf[7] = (uint8_t)seq;
    buf[8] = (uint8_t)(ack >> 24); buf[9] = (uint8_t)(ack >> 16);
    buf[10] = (uint8_t)(ack >> 8); buf[11] = (uint8_t)ack;
    buf[12] = 0x50;                  /* data offset = 5 */
    buf[13] = flags;
    buf[14] = 0xFF; buf[15] = 0xFF; /* window */
    buf[18] = 0; buf[19] = 0;       /* urgent */
    /* 伪首部求和（地址按线上字节序参与计算） */
    uint8_t ph[12];
    memcpy(ph, &src, 4);
    memcpy(ph + 4, &dst, 4);
    ph[8] = 0; ph[9] = IP_PROTO_TCP;
    uint16_t tlen = (uint16_t)(20 + plen);
    ph[10] = (uint8_t)(tlen >> 8); ph[11] = (uint8_t)tlen;
    uint32_t sum = csum_sum(ph, sizeof ph, 0);
    uint32_t hdr_sum = csum_sum(buf, 20, sum);
    uint32_t pl_sum = plen ? csum_sum(payload, plen, hdr_sum) : hdr_sum;
    uint16_t ck = csum_finish(pl_sum);
    buf[16] = (uint8_t)(ck >> 8); buf[17] = (uint8_t)ck;
    if (plen) memcpy(buf + 20, payload, plen);
    return 20 + plen;
}

/* 发一帧给 guest（含 virtio_net_hdr_v1(12B) + 以太网帧） */
static void be_emit(virtio_net_backend *b, const uint8_t *eth, size_t len) {
    if (!b->vdev || len == 0 || len > VNET_MAX_FRAME) { b->stat_drop++; return; }
    uint8_t *pkt = (uint8_t *)malloc(len + VNET_HDR_LEN);
    if (!pkt) { b->stat_drop++; return; }
    memset(pkt, 0, VNET_HDR_LEN);      /* virtio_net_hdr_v1：全 0 */
    memcpy(pkt + VNET_HDR_LEN, eth, len);
    int rc = virtio_mmio_net_rx(b->vdev, pkt, len + VNET_HDR_LEN);
    free(pkt);
    if (rc == 0) { b->stat_frames_out++; }
    else b->stat_drop++;
}

/* ---------------- 解析辅助 ---------------- */
static uint16_t rd_be16(const uint8_t *p) { return (uint16_t)((p[0] << 8) | p[1]); }
static uint32_t rd_be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}
static void wr_be32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);  p[3] = (uint8_t)v;
}

/* ---------------- ARP ---------------- */
static void handle_arp(virtio_net_backend *b, const uint8_t *frame, size_t len) {
    if (len < ETH_HDR_LEN + 28) return;
    const uint8_t *a = frame + ETH_HDR_LEN;
    if (rd_be16(a) != 1 || rd_be16(a + 2) != ETH_TYPE_IP || a[4] != 6 || a[5] != 4)
        return;
    uint16_t op = rd_be16(a + 6);
    if (op != 1) return;                        /* 只答请求 */
    const uint8_t *sha = a + 8;
    uint32_t spa;
    memcpy(&spa, a + 14, 4);
    uint32_t tpa;
    memcpy(&tpa, a + 24, 4);
    if (tpa != b->cfg.gw_ip && tpa != b->cfg.guest_ip) return;
    b->stat_arp_req++;
    uint8_t out[VNET_MAX_FRAME];
    size_t n = build_eth(out, sha, b->cfg.gw_mac, ETH_TYPE_ARP);
    uint8_t *r = out + n;
    wr_be32(r, 0x00010800);                     /* htype=1, ptype=0x0800 */
    r[4] = 6; r[5] = 4;
    r[6] = 0; r[7] = 2;                         /* reply */
    memcpy(r + 8, b->cfg.gw_mac, 6);
    memcpy(r + 14, &tpa, 4);                    /* 应答谁问的地址（网关或 guest） */
    memcpy(r + 18, sha, 6);
    memcpy(r + 24, &spa, 4);
    be_emit(b, out, n + 28);
    b->stat_arp_reply++;
}

/* ---------------- ICMP ---------------- */
static void handle_icmp(virtio_net_backend *b, const uint8_t *frame, size_t len,
                        uint32_t src, uint32_t dst, const uint8_t *ip) {
    size_t ihl = (size_t)(ip[0] & 0xF) * 4;
    const uint8_t *icmp = ip + ihl;
    size_t icmp_len = len - ETH_HDR_LEN - ihl;
    if (icmp_len < 8 || icmp[0] != 8) return;   /* 仅 echo request */
    if (dst != b->cfg.gw_ip) return;            /* 只代答发往网关的 echo */
    b->stat_icmp_req++;
    uint8_t out[VNET_MAX_FRAME];
    size_t n = build_eth(out, frame + 6, b->cfg.gw_mac, ETH_TYPE_IP);
    uint8_t payload[1500];
    size_t plen = icmp_len < sizeof payload ? icmp_len : sizeof payload;
    memcpy(payload, icmp, plen);
    payload[0] = 0;                             /* echo reply */
    payload[2] = 0; payload[3] = 0;
    uint16_t ck = ip_checksum(payload, plen);
    payload[2] = (uint8_t)(ck >> 8); payload[3] = (uint8_t)ck;
    size_t ipn = build_ipv4(out + n, dst, src, IP_PROTO_ICMP, payload, plen);
    be_emit(b, out, n + ipn);
    b->stat_icmp_reply++;
}

/* ---------------- UDP NAT ---------------- */
static struct udp_flow *udp_find(virtio_net_backend *b, uint32_t gip,
                                uint16_t gport, uint32_t pip, uint16_t pport) {
    for (int i = 0; i < UDP_FLOW_MAX; i++)
        if (b->udp[i].used && b->udp[i].gip == gip &&
            b->udp[i].gport == gport && b->udp[i].pip == pip &&
            b->udp[i].pport == pport)
            return &b->udp[i];
    return NULL;
}

static struct udp_flow *udp_create(virtio_net_backend *b, uint32_t gip,
                                   uint16_t gport, uint32_t pip,
                                   uint16_t pport) {
    struct udp_flow *f = udp_find(b, gip, gport, pip, pport);
    if (f) return f;
    int slot = -1;
    for (int i = 0; i < UDP_FLOW_MAX; i++)
        if (!b->udp[i].used) { slot = i; break; }
    if (slot < 0) { b->stat_drop++; return NULL; }
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) { b->stat_drop++; return NULL; }
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_port = htons(pport);
    sa.sin_addr.s_addr = host_dst(pip);
    if (connect(fd, (struct sockaddr *)&sa, sizeof sa) != 0) {
        close(fd);
        b->stat_drop++;
        return NULL;
    }
    int fl = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    f = &b->udp[slot];
    memset(f, 0, sizeof *f);
    f->used = 1;
    f->fd = fd;
    f->gip = gip; f->pip = pip;
    f->gport = gport; f->pport = pport;
    f->gen = ++b->udp_gen;
    return f;
}

static void handle_udp(virtio_net_backend *b, const uint8_t *frame, size_t len,
                       uint32_t src, uint32_t dst, const uint8_t *ip,
                       const uint8_t *udp, size_t ulen) {
    if (ulen < 8) return;
    uint16_t sport = rd_be16(udp), dport = rd_be16(udp + 2);
    const uint8_t *pl = udp + 8;
    size_t plen = ulen >= 8 ? ulen - 8 : 0;
    (void)len; (void)frame; (void)ip;
    struct udp_flow *f = udp_create(b, src, sport, dst, dport);
    if (!f) return;
    ssize_t w = send(f->fd, pl, plen, MSG_NOSIGNAL);
    if (w >= 0) { b->stat_udp_tx++; }
    else if (errno != EAGAIN && errno != EWOULDBLOCK) { b->stat_drop++; }
}

static void udp_poll(virtio_net_backend *b) {
    uint8_t rx[UDP_RX_BUF];
    for (int i = 0; i < UDP_FLOW_MAX; i++) {
        struct udp_flow *f = &b->udp[i];
        if (!f->used) continue;
        for (;;) {
            ssize_t n = recv(f->fd, rx, sizeof rx, 0);
            if (n <= 0) break;
            uint8_t out[VNET_MAX_FRAME];
            size_t en = build_eth(out, b->cfg.guest_mac, b->cfg.gw_mac,
                                  ETH_TYPE_IP);
            uint8_t udpbuf[UDP_RX_BUF + 8];
            size_t un = build_udp(udpbuf, f->pport, f->gport, rx, (size_t)n);
            size_t ipn = build_ipv4(out + en, f->pip, f->gip, IP_PROTO_UDP,
                                    udpbuf, un);
            be_emit(b, out, en + ipn);
            b->stat_udp_rx++;
        }
    }
}

/* ---------------- TCP 中继 ---------------- */
static uint32_t g_isn_state;
static uint32_t next_isn(void) {
    if (!g_isn_state) g_isn_state = (uint32_t)time(NULL) ^ (uint32_t)getpid();
    g_isn_state ^= g_isn_state << 13;
    g_isn_state ^= g_isn_state >> 17;
    g_isn_state ^= g_isn_state << 5;
    return g_isn_state ? g_isn_state : 0x12345678;
}

static struct tcp_sess *tcp_find(virtio_net_backend *b, uint32_t gip,
                                 uint16_t gport, uint32_t pip,
                                 uint16_t pport) {
    for (int i = 0; i < TCP_SESS_MAX; i++)
        if (b->tcp[i].used && b->tcp[i].gip == gip && b->tcp[i].gport == gport &&
            b->tcp[i].pip == pip && b->tcp[i].pport == pport)
            return &b->tcp[i];
    return NULL;
}

static struct tcp_sess *tcp_alloc(virtio_net_backend *b) {
    for (int i = 0; i < TCP_SESS_MAX; i++)
        if (!b->tcp[i].used) {
            memset(&b->tcp[i], 0, sizeof b->tcp[i]);
            b->tcp[i].used = 1;
            b->tcp[i].fd = -1;
            return &b->tcp[i];
        }
    b->stat_drop++;
    return NULL;
}

static void tcp_free(struct tcp_sess *s) {
    if (s->fd >= 0) close(s->fd);
    memset(s, 0, sizeof *s);
}

/* 向 guest 发一个 TCP 段（显式 seq/ack；payload 可空） */
static void tcp_seg(virtio_net_backend *b, struct tcp_sess *s,
                   uint32_t seq, uint32_t ack, uint8_t flags,
                   const uint8_t *pl, size_t plen) {
    uint8_t out[VNET_MAX_FRAME];
    size_t en = build_eth(out, b->cfg.guest_mac, b->cfg.gw_mac, ETH_TYPE_IP);
    uint8_t seg[20 + TCP_BUF];
    size_t sn = build_tcp(seg, s->pip, s->gip, s->pport, s->gport,
                          seq, ack, flags, pl, plen);
    size_t ipn = build_ipv4(out + en, s->pip, s->gip, IP_PROTO_TCP, seg, sn);
    be_emit(b, out, en + ipn);
}

static void tcp_to_guest(virtio_net_backend *b, struct tcp_sess *s,
                         uint8_t flags, const uint8_t *pl, size_t plen) {
    tcp_seg(b, s, s->gsnd_nxt, s->grcv_nxt, flags, pl, plen);
}

/* guest 数据写入宿主 socket（带暂存） */
static void tcp_guest_data(struct tcp_sess *s, const uint8_t *pl, size_t plen) {
    if (!plen) return;
    if (!s->host_up) {
        size_t room = TCP_BUF - s->gtom_len;
        size_t ncpy = plen < room ? plen : room;
        memcpy(s->gtom + s->gtom_len, pl, ncpy);
        s->gtom_len += (int)ncpy;
        return;
    }
    int off = 0;
    while (off < (int)plen) {
        ssize_t w = send(s->fd, pl + off, plen - off, MSG_NOSIGNAL);
        if (w > 0) { off += (int)w; continue; }
        if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            size_t room = TCP_BUF - s->gtom_len;
            size_t ncpy = plen - off < room ? plen - off : room;
            memcpy(s->gtom + s->gtom_len, pl + off, ncpy);
            s->gtom_len += (int)ncpy;
            break;
        }
        s->dead = 1;
        break;
    }
}

static void tcp_flush_pending(struct tcp_sess *s) {
    if (!s->gtom_len) return;
    int off = 0;
    while (off < s->gtom_len) {
        ssize_t w = send(s->fd, s->gtom + off, s->gtom_len - off, MSG_NOSIGNAL);
        if (w > 0) { off += (int)w; continue; }
        if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
        s->dead = 1;
        return;
    }
    if (off > 0) {
        memmove(s->gtom, s->gtom + off, s->gtom_len - off);
        s->gtom_len -= off;
    }
}

static void handle_tcp_guest(virtio_net_backend *b, const uint8_t *frame,
                             size_t len, uint32_t src, uint32_t dst,
                             const uint8_t *ip, const uint8_t *tcp,
                             size_t tcp_len) {
    (void)len; (void)frame; (void)ip;
    if (tcp_len < 20) return;
    uint16_t sport = rd_be16(tcp), dport = rd_be16(tcp + 2);
    uint32_t seq = rd_be32(tcp + 4), ack = rd_be32(tcp + 8);
    size_t doff = (size_t)((tcp[12] >> 4) & 0xF) * 4;
    uint8_t flags = tcp[13];
    const uint8_t *pl = tcp + doff;
    size_t plen = tcp_len > doff ? tcp_len - doff : 0;

    struct tcp_sess *s = tcp_find(b, src, sport, dst, dport);

    if (flags & TCP_FLAG_RST) {
        if (s) tcp_free(s);
        return;
    }
    if (s && s->role == 1) {
        /* 入站会话：对端是 guest 服务端（src=guest_ip:target_port） */
        if (flags & TCP_FLAG_SYN) {
            if (s->st == 0 && (flags & TCP_FLAG_ACK)) {
                /* guest SYN|ACK：握手第二步 */
                s->gisn = seq;
                s->grcv_nxt = seq + 1;
                /* gsnd_nxt 已 = oisn+1（ SYN 发送时设定） */
                tcp_to_guest(b, s, TCP_FLAG_ACK, NULL, 0);
                s->st = 2;
                b->stat_tcp_in++;
            }
            return;
        }
        if (s->st < 2) return;
        if (plen) {
            tcp_guest_data(s, pl, plen);
            s->grcv_nxt += (uint32_t)plen;
        }
        if (flags & TCP_FLAG_FIN) {
            if (s->fd >= 0) shutdown(s->fd, SHUT_WR);
            tcp_to_guest(b, s, TCP_FLAG_FIN | TCP_FLAG_ACK, NULL, 0);
            s->gsnd_nxt++;
            s->st = 3;
        } else if (plen) {
            /* 纯数据回送 ACK（seq/ack 由 tcp_to_guest 维护） */
            tcp_to_guest(b, s, TCP_FLAG_ACK, NULL, 0);
        }
        if (s->dead) tcp_free(s);
        return;
    }

    /* 出站会话：guest 是客户端（dst=目标） */
    if (!s) {
        if (!(flags & TCP_FLAG_SYN) || (flags & TCP_FLAG_ACK)) return;
        s = tcp_alloc(b);
        if (!s) return;
        s->role = 0;
        s->gip = src; s->gport = sport;
        s->pip = dst; s->pport = dport;
        s->oisn = next_isn();
        s->gisn = seq;
        s->gsnd_nxt = s->oisn + 1;
        s->grcv_nxt = seq + 1;
        s->fd = socket(AF_INET, SOCK_STREAM, 0);
        if (s->fd < 0) { tcp_free(s); return; }
        int fl = fcntl(s->fd, F_GETFL, 0);
        fcntl(s->fd, F_SETFL, fl | O_NONBLOCK);
        struct sockaddr_in sa;
        memset(&sa, 0, sizeof sa);
        sa.sin_family = AF_INET;
        sa.sin_port = htons(dport);
        sa.sin_addr.s_addr = host_dst(dst);
        int cr = connect(s->fd, (struct sockaddr *)&sa, sizeof sa);
        if (cr != 0 && errno != EINPROGRESS) {
            close(s->fd);
            tcp_free(s);
            return;
        }
        tcp_seg(b, s, s->oisn, seq + 1, TCP_FLAG_SYN | TCP_FLAG_ACK,
                 NULL, 0);
        s->st = 1;
        b->stat_tcp_out++;
        return;
    }
    if (s->st == 1 && (flags & TCP_FLAG_ACK) && ack == s->oisn + 1) {
        s->st = 2;                  /* 握手完成（host 可能仍在连接中） */
    }
    if (s->st >= 1 && plen) {
        tcp_guest_data(s, pl, plen);
        s->grcv_nxt += (uint32_t)plen;
    }
    if (flags & TCP_FLAG_FIN) {
        if (s->host_up && s->fd >= 0) shutdown(s->fd, SHUT_WR);
        tcp_to_guest(b, s, TCP_FLAG_FIN | TCP_FLAG_ACK, NULL, 0);
        s->gsnd_nxt++;
        s->st = 3;
    } else if (plen) {
        tcp_to_guest(b, s, TCP_FLAG_ACK, NULL, 0);
    }
    if (s->dead) tcp_free(s);
}

static void tcp_host_connect_check(struct tcp_sess *s) {
    if (s->host_up) return;
    int err = 0;
    socklen_t el = sizeof err;
    if (getsockopt(s->fd, SOL_SOCKET, SO_ERROR, &err, &el) != 0 || err != 0) {
        s->dead = 1;
        return;
    }
    s->host_up = 1;
    tcp_flush_pending(s);
}

static void tcp_poll(virtio_net_backend *b) {
    uint8_t rx[TCP_BUF];
    for (int i = 0; i < TCP_SESS_MAX; i++) {
        struct tcp_sess *s = &b->tcp[i];
        if (!s->used) continue;
        if (s->fd < 0) { tcp_free(s); continue; }
        if (!s->host_up) {
            tcp_host_connect_check(s);
            if (s->dead) { tcp_free(s); continue; }
        }
        for (;;) {
            ssize_t n = recv(s->fd, rx, sizeof rx, 0);
            if (n > 0) {
                tcp_to_guest(b, s, TCP_FLAG_PSH | TCP_FLAG_ACK, rx, (size_t)n);
                s->gsnd_nxt += (uint32_t)n;
                continue;
            }
            if (n == 0) {
                /* 宿主侧关闭：发 FIN 并停读 */
                if (s->st < 3) {
                    tcp_to_guest(b, s, TCP_FLAG_FIN | TCP_FLAG_ACK, NULL, 0);
                    s->gsnd_nxt++;
                    s->st = 3;
                }
                shutdown(s->fd, SHUT_RD);
                break;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) break;
            s->dead = 1;
            break;
        }
        if (s->dead) tcp_free(s);
    }
}

static void listen_accept(virtio_net_backend *b) {
    if (b->listen_fd < 0) return;
    for (;;) {
        int fd = accept4(b->listen_fd, NULL, NULL, SOCK_NONBLOCK);
        if (fd < 0) break;
        struct tcp_sess *s = tcp_alloc(b);
        if (!s) { close(fd); continue; }
        s->role = 1;
        s->fd = fd;
        s->host_up = 1;
        s->gip = b->cfg.guest_ip;
        s->gport = b->cfg.target_port;
        s->pip = b->cfg.gw_ip;
        s->pport = (uint16_t)(GW_PORT_EPHEMERAL_BASE +
                              (b->tcp_port_next++ % 10000));
        s->oisn = next_isn();
        s->gsnd_nxt = s->oisn + 1;
        s->st = 0;
        /* 合成 SYN 给 guest 服务端 */
        uint8_t out[VNET_MAX_FRAME];
        size_t en = build_eth(out, b->cfg.guest_mac, b->cfg.gw_mac, ETH_TYPE_IP);
        uint8_t seg[20];
        size_t sn = build_tcp(seg, s->pip, s->gip, s->pport, s->gport,
                              s->oisn, 0, TCP_FLAG_SYN, NULL, 0);
        size_t ipn = build_ipv4(out + en, s->pip, s->gip, IP_PROTO_TCP, seg, sn);
        be_emit(b, out, en + ipn);
    }
}

/* ---------------- IPv4 入口 ---------------- */
static void handle_ipv4(virtio_net_backend *b, const uint8_t *frame, size_t len) {
    const uint8_t *ip = frame + ETH_HDR_LEN;
    if (len < ETH_HDR_LEN + 20) return;
    size_t ihl = (size_t)(ip[0] & 0xF) * 4;
    if ((ip[0] >> 4) != 4 || ihl < 20) return;
    if (len < ETH_HDR_LEN + ihl) return;
    uint16_t total = rd_be16(ip + 2);
    if (total < ihl || len < ETH_HDR_LEN + total) return;
    uint8_t proto = ip[9];
    uint32_t src, dst;
    memcpy(&src, ip + 12, 4);
    memcpy(&dst, ip + 16, 4);

    if (proto == IP_PROTO_ICMP) {
        handle_icmp(b, frame, len, src, dst, ip);
    } else if (proto == IP_PROTO_UDP) {
        handle_udp(b, frame, len, src, dst, ip, ip + ihl,
                   total >= ihl ? total - ihl : 0);
    } else if (proto == IP_PROTO_TCP) {
        handle_tcp_guest(b, frame, len, src, dst, ip, ip + ihl,
                         total >= ihl ? total - ihl : 0);
    } else {
        b->stat_drop++;
    }
}

void virtio_net_backend_send(virtio_net_backend *b, const uint8_t *frame,
                             size_t len) {
    if (!b || !frame || len < ETH_HDR_LEN || len > VNET_MAX_FRAME) {
        if (b) b->stat_drop++;
        return;
    }
    b->stat_frames_in++;
    uint16_t type = rd_be16(frame + 12);
    if (type == ETH_TYPE_ARP) {
        handle_arp(b, frame, len);
    } else if (type == ETH_TYPE_IP) {
        handle_ipv4(b, frame, len);
    } else {
        b->stat_drop++;
    }
}

void virtio_net_backend_poll(virtio_net_backend *b) {
    if (!b) return;
    listen_accept(b);
    if (b->cfg.udp_nat) udp_poll(b);
    if (b->cfg.tcp_relay) tcp_poll(b);
}

/* ---------------- 生命周期 ---------------- */
virtio_net_backend *virtio_net_backend_new(const virtio_net_cfg *cfg,
                                           virtio_mmio *vdev) {
    virtio_net_backend *b = (virtio_net_backend *)calloc(1, sizeof(*b));
    if (!b) return NULL;
    if (cfg) b->cfg = *cfg;
    else virtio_net_cfg_default(&b->cfg);
    b->vdev = vdev;
    b->listen_fd = -1;
    if (b->cfg.listen_port) {
        int fd = socket(AF_INET, SOCK_STREAM, 0);
        if (fd >= 0) {
            int one = 1;
            setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
            struct sockaddr_in sa;
            memset(&sa, 0, sizeof sa);
            sa.sin_family = AF_INET;
            sa.sin_port = htons((uint16_t)b->cfg.listen_port);
            sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            if (bind(fd, (struct sockaddr *)&sa, sizeof sa) == 0 &&
                listen(fd, 4) == 0) {
                int fl = fcntl(fd, F_GETFL, 0);
                fcntl(fd, F_SETFL, fl | O_NONBLOCK);
                b->listen_fd = fd;
            } else {
                close(fd);
            }
        }
    }
    return b;
}

void virtio_net_backend_free(virtio_net_backend *b) {
    if (!b) return;
    for (int i = 0; i < UDP_FLOW_MAX; i++)
        if (b->udp[i].used && b->udp[i].fd >= 0) close(b->udp[i].fd);
    for (int i = 0; i < TCP_SESS_MAX; i++)
        if (b->tcp[i].used && b->tcp[i].fd >= 0) close(b->tcp[i].fd);
    if (b->listen_fd >= 0) close(b->listen_fd);
    free(b);
}

int virtio_net_backend_dbg(virtio_net_backend *b, const char *name,
                           uint64_t *out) {
    if (!b || !name || !out) return -1;
    if (!strcmp(name, "frames_in"))    { *out = b->stat_frames_in; return 0; }
    if (!strcmp(name, "frames_out"))   { *out = b->stat_frames_out; return 0; }
    if (!strcmp(name, "arp_req"))      { *out = b->stat_arp_req; return 0; }
    if (!strcmp(name, "arp_reply"))    { *out = b->stat_arp_reply; return 0; }
    if (!strcmp(name, "icmp_req"))     { *out = b->stat_icmp_req; return 0; }
    if (!strcmp(name, "icmp_reply"))   { *out = b->stat_icmp_reply; return 0; }
    if (!strcmp(name, "udp_tx"))       { *out = b->stat_udp_tx; return 0; }
    if (!strcmp(name, "udp_rx"))       { *out = b->stat_udp_rx; return 0; }
    if (!strcmp(name, "tcp_out"))      { *out = b->stat_tcp_out; return 0; }
    if (!strcmp(name, "tcp_in"))       { *out = b->stat_tcp_in; return 0; }
    if (!strcmp(name, "drop"))         { *out = b->stat_drop; return 0; }
    if (!strcmp(name, "listen_port"))  { *out = b->cfg.listen_port; return 0; }
    return -1;
}
