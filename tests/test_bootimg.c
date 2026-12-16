/* test_bootimg.c — 波11 L4b Android boot/vendor_boot/init_boot 解析装载验收
 *
 * 用法: ./build/test_bootimg <dtb>
 * 自检项（不依赖外部资产，全部合成镜像）：
 *   1. 手工构造 boot.img v4（含伪 Linux Image 头）与 vendor_boot.img v4
 *      （vendor ramdisk + dtb + bootconfig）
 *   2. armemu_android_parse 校验各字段与段偏移
 *   3. armemu_boot_android_setup 后：内核落在 PHYS_BASE+text_offset、
 *      x0=DTB、initramfs = vendor||generic（中间无页对齐空隙）、
 *      bootconfig footer 可解（size/checksum/magic 一致）
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "arm64.h"
#include "arm64_internal.h"
#include "machine.h"

#define MEM_SIZE   (ARMEMU_PHYS_BASE + ARMEMU_DRAM_SIZE)
#define TEST_PAGES 4096

static uint32_t le32w(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
    return v;
}
static void le64w(uint8_t *p, uint64_t v) {
    le32w(p, (uint32_t)v); le32w(p + 4, (uint32_t)(v >> 32));
}
static void put_str(uint8_t *dst, size_t cap, const char *s) {
    memset(dst, 0, cap);
    strncpy((char *)dst, s, cap - 1);
}
static int fail(const char *why) { fprintf(stderr, "FAIL: %s\n", why); return 1; }

/* 构造一个能通过 armemu_boot_parse_image 的最小 Linux Image 伪装 */
static size_t make_fake_image(uint8_t *buf, size_t cap) {
    if (cap < 0x200) return 0;
    memset(buf, 0, 0x200);
    memcpy(buf + 0x38, "ARM\x64", 4);
    le64w(buf + 0x08, 0x80000);     /* text_offset */
    le64w(buf + 0x10, 0x200);       /* image_size */
    buf[0] = 0x11; buf[1] = 0x22; buf[2] = 0x33; buf[4] = 0x55; buf[5] = 0x66;
    return 0x200;
}

static uint8_t *g_dtb;
static size_t g_dtb_sz;

static int find_bytes(const uint8_t *hay, size_t hn, const char *needle) {
    size_t nn = strlen(needle);
    if (nn > hn) return -1;
    for (size_t i = 0; i + nn <= hn; i++)
        if (memcmp(hay + i, needle, nn) == 0) return (int)i;
    return -1;
}

int main(int argc, char **argv) {
    if (argc < 2) { fprintf(stderr, "usage: %s <dtb>\n", argv[0]); return 2; }
    FILE *f = fopen(argv[1], "rb");
    if (!f) return fail("open dtb");
    fseek(f, 0, SEEK_END); long dn = ftell(f); fseek(f, 0, SEEK_SET);
    g_dtb = malloc(dn); g_dtb_sz = (size_t)dn;
    if (fread(g_dtb, 1, dn, f) != (size_t)dn) return fail("read dtb");
    fclose(f);

    /* ---------- 1) boot.img v4 ---------- */
    static uint8_t boot[TEST_PAGES * 8];
    memset(boot, 0, sizeof boot);
    memcpy(boot, "ANDROID!", 8);
    uint8_t img[0x200];
    size_t ksz = make_fake_image(img, sizeof img);
    uint32_t ks = (uint32_t)ksz;
    const char *gen = "GENERIC-RAMDISK-CONTENT";
    uint32_t rs = (uint32_t)strlen(gen);
    le32w(boot + 0x08, ks);
    le32w(boot + 0x0C, rs);
    le32w(boot + 0x14, 1584);           /* header_size */
    le32w(boot + 0x28, 4);              /* header_version */
    put_str(boot + 0x2C, 1536, "console=ttyAMA0");
    uint32_t koff = TEST_PAGES;
    uint32_t roff = koff + ((ks + TEST_PAGES - 1) / TEST_PAGES) * TEST_PAGES;
    memcpy(boot + koff, img, ksz);
    memcpy(boot + roff, gen, rs);
    size_t boot_sz = roff + rs;

    /* ---------- 2) vendor_boot.img v4 ---------- */
    static uint8_t vb[TEST_PAGES * 8];
    memset(vb, 0, sizeof vb);
    memcpy(vb, "VNDRBOOT", 8);
    const char *vrd = "VENDOR-RAMDISK-CONTENT";
    uint32_t vrs = (uint32_t)strlen(vrd);
    const char *bc = "androidboot.hardware = armemu\n";
    uint32_t bcs = (uint32_t)strlen(bc);
    le32w(vb + 0x08, 4);                /* header_version */
    le32w(vb + 0x0C, TEST_PAGES);       /* page_size */
    le32w(vb + 0x18, vrs);              /* vendor_ramdisk_size */
    le32w(vb + 0x834, (uint32_t)g_dtb_sz);
    le64w(vb + 0x838, 0x41000000ull);   /* dtb_addr（仅记录） */
    le32w(vb + 0x840, 108);             /* table_size（1 entry） */
    le32w(vb + 0x844, 1);               /* entry_num */
    le32w(vb + 0x848, 108);             /* entry_size */
    le32w(vb + 0x84C, bcs);             /* bootconfig_size */
    put_str(vb + 0x1C, 2048, "androidboot.vendor=armemu");
    uint32_t vroff = TEST_PAGES;
    uint32_t dtoff = vroff + ((vrs + TEST_PAGES - 1) / TEST_PAGES) * TEST_PAGES;
    uint32_t tbloff = dtoff + ((g_dtb_sz + TEST_PAGES - 1) / TEST_PAGES) * TEST_PAGES;
    /* 每个实体页对齐：bootconfig 段紧跟在页对齐后的 table 之后 */
    uint32_t bcoff = tbloff + ((108 + TEST_PAGES - 1) / TEST_PAGES) * TEST_PAGES;
    memcpy(vb + vroff, vrd, vrs);
    memcpy(vb + dtoff, g_dtb, g_dtb_sz);
    memcpy(vb + bcoff, bc, bcs);
    size_t vb_sz = bcoff + bcs;

    /* ---------- 3) 解析校验 ---------- */
    armemu_android_img bi, vi;
    if (armemu_android_parse(boot, boot_sz, ARMEMU_ANDROID_KIND_BOOT, &bi) != 0)
        return fail("parse boot");
    if (bi.version != 4 || bi.kernel_size != ks || bi.ramdisk_size != rs)
        return fail("boot header fields");
    if (bi.kernel_off != koff || bi.ramdisk_off != roff) return fail("boot seg offsets");
    if (strcmp(bi.cmdline, "console=ttyAMA0") != 0) return fail("boot cmdline");

    if (armemu_android_parse(vb, vb_sz, ARMEMU_ANDROID_KIND_VENDOR_BOOT, &vi) != 0)
        return fail("parse vendor_boot");
    if (vi.version != 4 || vi.page_size != TEST_PAGES || vi.ramdisk_size != vrs)
        return fail("vendor_boot header fields");
    if (vi.dtb_size != g_dtb_sz || vi.bootconfig_size != bcs)
        return fail("vendor_boot dtb/bootconfig sizes");
    if (vi.ramdisk_off != vroff || vi.dtb_off != dtoff || vi.bootconfig_off != bcoff)
        return fail("vendor_boot seg offsets");

    /* ---------- 4) 装载 ---------- */
    emu64 *e = emu64_new(MEM_SIZE);
    if (!e) return fail("emu alloc");
    uint64_t entry = 0;
    if (armemu_boot_android_setup(e, boot, boot_sz, vb, vb_sz, NULL, 0,
                                  NULL, 0, &entry) != 0)
        return fail("android boot setup");

    if (e->x[0] == 0) return fail("x0(DTB) 未设置");
    /* DTB 内容与源一致 */
    /* DTB 允许被 bootloader 回填 linux,initrd-start/end（原值 0 → 非 0）；
    其余字节必须逐字节一致 */
    for (size_t i = 0; i < g_dtb_sz; i++) {
        if (e->mem[e->x[0] + i] != g_dtb[i] && g_dtb[i] != 0)
            return fail("DTB 内容不一致");
    }
    if (memcmp(e->mem + e->x[0], "\xd0\x0d\xfe\xed", 4) != 0) return fail("DTB magic");    /* 内核落在 PHYS_BASE + text_offset(=0x80000) */
    uint64_t want = ARMEMU_PHYS_BASE + 0x80000;
    if (memcmp(e->mem + want, img, ksz) != 0) return fail("内核未落在 PHYS_BASE+text_offset");
    if (entry != want) return fail("入口 != PHYS_BASE+text_offset");
    if (e->el != 2 || e->daif != 0xF) return fail("启动状态非 EL2/DAIF 屏蔽");

    /* initramfs 应包含 vendor||generic 且中间无页对齐空隙 */
    int off_v = find_bytes(e->mem, e->memsz, vrd);
    if (off_v < 0) return fail("guest 内找不到 vendor ramdisk");
    if (memcmp(e->mem + off_v, vrd, vrs) != 0) return fail("vendor ramdisk 内容错");
    if (memcmp(e->mem + off_v + vrs, gen, rs) != 0)
        return fail("generic ramdisk 未紧随 vendor（存在页对齐空隙或顺序错误）");
    /* bootconfig trailer 校验 */
    int off_bc = find_bytes(e->mem + off_v, e->memsz - (size_t)off_v, "#BOOTCONFIG\n");
    if (off_bc < 0) return fail("guest 内找不到 bootconfig magic");
    size_t mpos = (size_t)off_v + (size_t)off_bc;
    if (mpos < 8) return fail("bootconfig magic 位置非法");
    const uint8_t *foot = e->mem + mpos - 8;
    uint32_t sz = foot[0] | (foot[1] << 8) | (foot[2] << 16) | ((uint32_t)foot[3] << 24);
    uint32_t csum = foot[4] | (foot[5] << 8) | (foot[6] << 16) | ((uint32_t)foot[7] << 24);
    if (mpos + 12 > e->memsz || sz == 0 || mpos - 8 < sz) return fail("bootconfig size 非法");
    uint32_t sum = 0;
    for (uint32_t i = 0; i < sz; i++) sum += e->mem[mpos - 8 - sz + i];
    if (sum != csum) return fail("bootconfig checksum 不符");
    /* footer 前 8 字节（size+csum）之前是 bootconfig text，应命中 androidboot 行 */
    if (find_bytes(e->mem + mpos - 8 - sz, sz, "androidboot.hardware = armemu") < 0)
        return fail("bootconfig text 内容缺失");

    printf("ANDROID BOOTIMG PASS (kernel=%u vendor_rd=%u generic_rd=%u bc=%u)\n",
           ks, vrs, rs, bcs);
    free(g_dtb);
    emu64_free(e);
    return 0;
}
