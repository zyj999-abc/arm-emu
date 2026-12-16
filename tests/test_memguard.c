/* test_memguard.c — r14：DTB RAM 越界防护双向单测；波9 扩展多 memory 节点
 *
 * 正向：DTB 声明的 RAM 顶 ≤ memsz → armemu_boot_setup 成功（返回 0）；
 * 反向：DTB 声明的 RAM 顶 > memsz → boot_setup 拒绝（返回 -1），
 *       且 armemu_dtb_ram_range / armemu_dtb_ram_top 可解析出正确值。
 * 编译由 Makefile check 目标驱动。
 */
#include <stdio.h>
#include <string.h>
#include <core/arm64.h>

static uint8_t g_img[0x40];

/* 构造最小 DTB：根下 n 个 memory@* 节点，reg=<base_hi base_lo size_hi size_lo>。 */
static int build_dtb_segs(uint8_t *d, int cap, const uint64_t *bases,
                          const uint64_t *sizes, int n) {
    const char *prop = "reg";
    int off_struct = 40, nsz = 4;
    memset(d, 0, (size_t)cap);
    uint8_t st[1024];
    int sn = 0;
#define P32(v) do { if (sn + 4 > (int)sizeof st) return -1; \
    st[sn] = (uint8_t)((v) >> 24); st[sn+1] = (uint8_t)((v) >> 16); \
    st[sn+2] = (uint8_t)((v) >> 8); st[sn+3] = (uint8_t)(v); sn += 4; } while (0)
    P32(1); P32(0);                    /* BEGIN_NODE ""（根） */
    for (int i = 0; i < n; i++) {
        char nm[32];
        snprintf(nm, sizeof nm, "memory@%llx", (unsigned long long)bases[i]);
        P32(1);
        int nmlen = (int)strlen(nm) + 1;
        if (sn + nmlen > (int)sizeof st) return -1;
        memcpy(st + sn, nm, (size_t)nmlen); sn += nmlen; sn = (sn + 3) & ~3;
        P32(3); P32(16); P32(0);       /* PROP reg, nameoff 0, 16B */
        for (int j = 0; j < 4; j++) {
            uint32_t w = (j < 2) ? (uint32_t)(bases[i] >> (32 - 32 * j))
                                 : (uint32_t)(sizes[i] >> (32 - 32 * (j - 2)));
            P32(w);
        }
        P32(2);                        /* END_NODE */
    }
    P32(2);                            /* END_NODE（根） */
    P32(9);                            /* END */
    int off_strings = off_struct + sn;
    int total = off_strings + nsz;
    if (off_strings + nsz > cap) return -1;
    memcpy(d + off_struct, st, (size_t)sn);
    memcpy(d + off_strings, prop, nsz);
    /* FDT 头：magic/totalsize/off_rsvmap/off_struct/off_strings/size_strings/size_rsvmap */
    int hdr[7] = { 0xD00DFEED, total, 0, off_struct, off_strings, nsz, 0 };
    for (int i = 0; i < 7; i++) {
        if (4 + 4 * i > cap) return -1;
        d[4 * i] = (uint8_t)(hdr[i] >> 24); d[4 * i + 1] = (uint8_t)(hdr[i] >> 16);
        d[4 * i + 2] = (uint8_t)(hdr[i] >> 8); d[4 * i + 3] = (uint8_t)hdr[i];
    }
    return total;
#undef P32
}

static int build_dtb(uint8_t *d, int cap, uint64_t base, uint64_t size) {
    return build_dtb_segs(d, cap, &base, &size, 1);
}

static int failures;
static void expect(const char *tag, int cond) {
    printf("[memguard] %s: %s\n", tag, cond ? "PASS" : "FAIL");
    if (!cond) failures++;
}

int main(void) {
    /* 最小合法 Image 头：magic "ARM\x64" @0x38 */
    g_img[0x38] = 0x41; g_img[0x39] = 0x52; g_img[0x3a] = 0x4D; g_img[0x3b] = 0x64;

    static uint8_t dtb[512];
    uint64_t base = 0, size = 0, top = 0;

    /* 解析器正向：能取出 base/size/top */
    int n = build_dtb(dtb, sizeof dtb, 0x40000000ull, 0x4000000ull /* 64MB */);
    expect("build_dtb", n > 0);
    expect("parse ok", armemu_dtb_ram_range(dtb, (size_t)n, &base, &size) == 0);
    expect("parse base", base == 0x40000000ull);
    expect("parse size", size == 0x4000000ull);
    expect("top ok", armemu_dtb_ram_top(dtb, (size_t)n, &top) == 0 && top == 0x44000000ull);

    /* 正向：RAM 顶 0x44000000 ≤ memsz → boot_setup 成功 */
    {
        emu64 *e = emu64_new(0x44000000ull);
        uint64_t entry = 0;
        expect("setup ok when RAM fits",
               armemu_boot_setup(e, g_img, sizeof g_img, dtb, (size_t)n, &entry) == 0);
        emu64_free(e);
    }
    /* 反向：同一 DTB 但 memsz 只到 RAM 顶之下 → 拒绝 */
    {
        emu64 *e = emu64_new(0x44000000ull - 0x1000ull);
        uint64_t entry = 0;
        expect("setup rejected when RAM overflows backing",
               armemu_boot_setup(e, g_img, sizeof g_img, dtb, (size_t)n, &entry) != 0);
        emu64_free(e);
    }

    /* 波9 多 memory：取所有节点最大顶地址做守卫 */
    {
        uint64_t bases[2] = {0x40000000ull, 0x60000000ull};
        uint64_t sizes[2] = {0x4000000ull, 0x4000000ull};   /* 各 64MB */
        int m = build_dtb_segs(dtb, sizeof dtb, bases, sizes, 2);
        expect("build_dtb multi", m > 0);
        expect("multi top",
               armemu_dtb_ram_top(dtb, (size_t)m, &top) == 0 && top == 0x64000000ull);
        /* 顶恰等于 memsz 放行 */
        emu64 *e = emu64_new(0x64000000ull);
        uint64_t entry = 0;
        expect("multi setup ok at exact top",
               armemu_boot_setup(e, g_img, sizeof g_img, dtb, (size_t)m, &entry) == 0);
        emu64_free(e);
        /* 低于最大顶即拒绝（即使首段 64MB 仍放得下）：0x6400_0000 - 1 */
        e = emu64_new(0x64000000ull - 1);
        expect("multi setup rejected below max top",
               armemu_boot_setup(e, g_img, sizeof g_img, dtb, (size_t)m, &entry) != 0);
        emu64_free(e);
    }

    /* 反向：无 DTB（magic 错）→ 解析失败返回 -1 */
    {
        dtb[0] = 0;
        expect("bad magic rejected",
               armemu_dtb_ram_range(dtb, 64, &base, &size) != 0);
        expect("bad magic top rejected",
               armemu_dtb_ram_top(dtb, 64, &top) != 0);
    }

    printf("[memguard] failures=%d\n", failures);
    return failures ? 1 : 0;
}
