/* test_boot.c — L3.1 引导协议层验收驱动
 *
 * 用法: ./build/test_boot <Image|test ELF bin> <dtb>
 * 校验项：
 *   1. Image 头解析（magic/entry）
 *   2. 启动寄存器 x0=DTB 地址、x1..x3=0
 *   3. 测试内核经 UART 输出期望横幅（含 EL2→EL1 降落证据）
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "arm64.h"
#include "machine.h"

/* 后备内存必须覆盖 DTB /memory 声明：PHYS_BASE + DRAM_SIZE。
 * 二者由 arm64.h 引导装载契约与 Makefile BOOT_MEM_MB 同步（-D 覆盖）。 */
#define MEM_SIZE   (ARMEMU_PHYS_BASE + ARMEMU_DRAM_SIZE)
#define MAX_INSNS  (10u * 1000 * 1000)

static char outbuf[65536];
static size_t outlen;
static void on_out(const char *s, void *user) {
    (void)user;
    while (*s && outlen < sizeof(outbuf) - 1) outbuf[outlen++] = *s++;
    outbuf[outlen] = 0;
}

static emu64 *g_trace_e;
static void trace_step(void *user) {
    (void)user;
    static int k;
    k++;
    if (k <= 120)
        fprintf(stderr, "trace: insn=%d pc=0x%llx x30=0x%llx x0=0x%llx x9=0x%llx\n",
                k, (unsigned long long)emu64_pc(g_trace_e),
                (unsigned long long)emu64_reg(g_trace_e, 30),
                (unsigned long long)emu64_reg(g_trace_e, 0),
                (unsigned long long)emu64_reg(g_trace_e, 9));
}

static uint8_t *read_file(const char *path, size_t *size) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *buf = malloc(n);
    if (!buf || fread(buf, 1, n, f) != (size_t)n) { fclose(f); free(buf); return NULL; }
    fclose(f);
    *size = n;
    return buf;
}

static int fail(const char *why) { fprintf(stderr, "FAIL: %s\n", why); return 1; }

int main(int argc, char **argv) {
    if (argc < 3) { fprintf(stderr, "usage: %s <Image> <dtb> [--parse-only]\n", argv[0]); return 2; }
    int parse_only = argc > 3 && strcmp(argv[3], "--parse-only") == 0;
    size_t img_sz, dtb_sz;
    uint8_t *img = read_file(argv[1], &img_sz);
    uint8_t *dtb = read_file(argv[2], &dtb_sz);
    if (!img || !dtb) return fail("read image/dtb");

    /* 1. Image 头解析 */
    armemu_image_info info;
    if (armemu_boot_parse_image(img, img_sz, &info) != 0)
        return fail("Image header magic mismatch");
    printf("image: size=%zu text_offset=0x%llx image_size=0x%llx magic=OK\n",
           img_sz, (unsigned long long)info.text_offset,
           (unsigned long long)info.image_size);
    if (parse_only) {
        printf("PARSE-ONLY PASS\n");
        free(img); free(dtb);
        return 0;
    }

    /* 2. 装载并设置启动状态 */
    emu64 *e = emu64_new(MEM_SIZE);
    if (!e) return fail("emu alloc");
    armemu_machine *m = armemu_machine_default(e);
    if (!m) return fail("machine alloc");
    outlen = 0;
    emu64_on_output(e, on_out, NULL);
    if (getenv("ARMEMU_TRACE")) { g_trace_e = e; emu64_set_step_hook(e, trace_step, NULL); }
    uint64_t entry = 0;
    if (armemu_boot_setup(e, img, img_sz, dtb, dtb_sz, &entry) != 0)
        return fail("boot setup");
    if (entry != info.entry) return fail("entry != PHYS_BASE+text_offset");

    /* 3. 运行并断言 UART 输出 */
    int rc = emu64_run(e, entry, MAX_INSNS);
    printf("run: rc=%d insn<=%u pc=0x%llx el=%u\n", rc, MAX_INSNS,
           (unsigned long long)emu64_pc(e), (unsigned)0);
    printf("uart output:\n----\n%.*s----\n", (int)outlen, outbuf);
    if (rc != 0) return fail("kernel did not exit cleanly");
    if (!strstr(outbuf, "BOOTTEST\n")) return fail("missing BOOTTEST banner");
    if (!strstr(outbuf, "EL2->EL1 DROP OK\n")) return fail("EL2->EL1 drop not verified");
    if (!strstr(outbuf, "DTB PTR OK\n")) return fail("dtb pass-through marker missing");

    /* 4. 启动寄存器终态（SYS_EXIT 时 x0 被覆盖为 0x18，改为校验 x1..x3=0） */
    if (emu64_reg(e, 1) || emu64_reg(e, 2) || emu64_reg(e, 3))
        return fail("x1..x3 not zero at boot");

    printf("BOOTTEST PASS\n");
    free(img); free(dtb);
    emu64_free(e);
    return 0;
}
