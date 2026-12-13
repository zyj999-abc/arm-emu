/* t_r50d.c — r50 最小隔离：busybox 真实 strcspn(0x401040-0x4010d8) 对
 * "exec\0..." + CTL 字符集(0x87 83 81 82 84 88 89 85 86) 的扫描，
 * 验证位图 NUL 位（stp x6=1 强制）能否终止扫描（真机预期返回 4）。
 * 布局：strcspn@0x1000、驱动@0x8000、str@0x9000、set@0x9100、res@0x9200、sp=0xF0000 */
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include "arm64_internal.h"

static void emit(unsigned char *b, int *n, uint32_t w) {
    b[(*n)++] = w; b[(*n)++] = w >> 8; b[(*n)++] = w >> 16; b[(*n)++] = w >> 24;
}
static uint32_t movz(int sf, int rd, uint32_t imm16, int hw) {
    return (sf ? 0xD2800000u : 0x52800000u) | (hw << 21) | (imm16 << 5) | rd;
}
/* bl <target>：pc 为当前指令地址 */
static uint32_t bl(uint32_t pc, uint32_t target) {
    return 0x94000000u | (((target - pc) / 4) & 0x3FFFFFFu);
}

static int dumped;
static void hook(void *user) {
    emu64 *e = (emu64 *)user;
    if (dumped >= 24) return;
    const char *nm = 0;
    if (e->pc == 0x105cull) nm = "post-ldr";
    else if (e->pc == 0x1060ull) nm = "post-ushr";
    else if (e->pc == 0x1064ull) nm = "post-bicv";
    else if (e->pc == 0x1068ull) nm = "post-tbl";
    else if (e->pc == 0x106cull) nm = "post-sshl";
    else if (e->pc == 0x1070ull) nm = "post-cmlt";
    else if (e->pc == 0x1074ull) nm = "post-shrn";
    else if (e->pc == 0x1078ull) nm = "post-fmov";
    if (nm) {
        printf("[%s] v0:", nm);
        for (int i = 0; i < 16; i++) printf(" %02x", e->fregs[0][i]);
        printf(" x2=%llx x5=%llx\n",
               (unsigned long long)e->x[2], (unsigned long long)e->x[5]);
        dumped++;
    }
}

int main(void) {
    emu64 *e = emu64_new(1u << 20);
    /* busybox strcspn 全函数拷入 0x1000 */
    FILE *f = fopen("build/l4/rootfs/usr/bin/busybox", "rb");
    if (!f) { printf("no busybox\n"); return 1; }
    fseek(f, 0x401040 - 0x400000, SEEK_SET);
    unsigned char fn[0x98];
    if (fread(fn, 1, sizeof fn, f) != sizeof fn) { printf("read fail\n"); return 1; }
    fclose(f);
    emu64_load(e, fn, sizeof fn, 0x1000);

    /* 数据：str="exec\0..." @0x9000；set=ash CTL 段 @0x9100 */
    unsigned char str[32];
    memset(str, 0, sizeof str);
    memcpy(str, "exec", 4);
    emu64_load(e, str, sizeof str, 0x9000);
    unsigned char set[16];
    memset(set, 0, sizeof set);
    {   const unsigned char ctl[9] = { 0x87, 0x83, 0x81, 0x82, 0x84, 0x88, 0x89, 0x85, 0x86 };
        memcpy(set, ctl, 9);
    }
    emu64_load(e, set, sizeof set, 0x9100);

    /* 驱动 @0x8000 */
    unsigned char buf[64]; int n = 0;
    emit(buf, &n, movz(1, 0, 0x9000, 0));   /* x0 = str */
    emit(buf, &n, movz(1, 1, 0x9100, 0));   /* x1 = set */
    emit(buf, &n, movz(1, 2, 0xF0000, 0));  /* x2 = sp 区 */
    emit(buf, &n, 0x9100005Fu);             /* add sp, x2, #0 */
    emit(buf, &n, bl(0x8000 + n, 0x1000));  /* bl strcspn */
    emit(buf, &n, movz(1, 3, 0x9200, 0));   /* x3 = res */
    emit(buf, &n, 0xF9000060u);             /* str x0, [x3] */
    emit(buf, &n, 0xD4000001u);             /* hlt */
    emu64_load(e, buf, n, 0x8000);
    e->sp[0] = 0xF0000;                     /* 用户栈 */
    e->sp[1] = 0xF0000;
    e->step_hook = hook; e->step_hook_user = e;
    int rc = emu64_run(e, 0x8000, 1000000);
    printf("rc=%d err=%d pc=%llx\n", rc, emu64_last_error(e),
           (unsigned long long)e->pc);
    unsigned long long res = 0;
    memcpy(&res, e->mem + 0x9200, 8);
    printf("strcspn result = %llu (真机预期 4)\n", res);
    /* 位图栈区（sp=0xEFFE0）回读 */
    printf("bitmap @0xEFFE0:");
    for (int i = 0; i < 32; i++) printf(" %02x", e->mem[0xEFFE0 + i]);
    printf("\n");
    emu64_free(e);
    return 0;
}
