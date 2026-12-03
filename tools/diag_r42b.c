/* diag_r42b.c — r42 探针 v2：定位把 pfn bits45/46 带进 0x5f04f8 叶子描述符的写入者。
 * ①首次 2f(5f04f8) 时 walk_dump 四级描述符 → 拿到 L2/L3（PT 页）PA；
 * ②mem_hook 盯写入这些 PT 页的每一次 store（pc/el/val，限容）；
 * ③全局捕捉 val>>45&3 !=0 且 val bit0=1 的描述符写入（污染形态）。
 * 编译：clang -g -O1 -I core -I tools -o build/diag_r42b tools/diag_r42b.c \
 *       core/arm64.c core/machine.c core/boot.c
 */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "arm64_internal.h"
#include "machine.h"

#define TGT_VA 0x5f04f8ull

static armemu_machine *M;
static int n_2f, n_ptw, n_poll;
static uint64_t pt_page_pa[5];   /* 各级表页 PA */

static void mem_cb(void *user, uint64_t va, uint64_t pa, int bytes,
                   uint64_t val, int is_write, int walked) {
    (void)user;
    if (!is_write) return;
    /* ③ 全局捕捉污染形态的描述符写入（叶子/表项均判） */
    if (bytes == 8 && (val & 1) && ((val >> 45) & 3) && n_poll < 24) {
        /* 排除合法高位：PA 范围 0x40000000-0x43ffffff → desc pfn 域合法形态
         * bit12..47 内 pfn<0x44000 且 bits45/46 属 pfn 域 → 污染 */
        n_poll++;
        fprintf(stderr, "[poll-w %d] pc=%llx el=%d va=%llx pa=%llx val=%llx\n",
                n_poll, (unsigned long long)((emu64 *)0), 0, /* pc 填不了，用 hook 打 */
                (unsigned long long)va, (unsigned long long)pa,
                (unsigned long long)val);
    }
    (void)bytes;
}

/* 污染形态捕捉需要 pc —— mem_hook 拿不到，改在 emu64 侧直接拦： */
static int want_pt_watch;
static uint64_t l3_page_pa, l2_page_pa;

static void hook(void *user) {
    emu64 *e = (emu64 *)user;
    armemu_machine_tick(M);
    if (want_pt_watch && (e->el & 3) == 1 && n_2f == 0) {
        /* 在内核处理完 COW 返回 EL0 前，walk 一次拿 PT 页 */
    }
    if (n_2f < 1 && (e->el & 3) == 0) {
        unsigned ec = (e->esr_el1 >> 26) & 0x3f;
        if (ec == 0x24 && e->far_el1 == TGT_VA) {
            n_2f++;
            uint64_t desc[4] = {0};
            armemu_dbg_walk_dump(e, TGT_VA, desc);
            printf("[2f] leaf=%llx\n  l0=%llx l1=%llx l2=%llx l3=%llx\n",
                   (unsigned long long)desc[3],
                   (unsigned long long)desc[0], (unsigned long long)desc[1],
                   (unsigned long long)desc[2], (unsigned long long)desc[3]);
            /* 手工重走一遍拿各级表 PA */
            uint64_t root = e->ttbr0_el1 & 0xFFFFFFFFF000ull;
            static const int shifts[4] = {39, 30, 21, 12};
            uint64_t table = root;
            for (int lvl = 0; lvl < 4; lvl++) {
                uint64_t d;
                uint64_t pte_pa = table + ((TGT_VA >> shifts[lvl]) & 0x1FF) * 8;
                memcpy(&d, e->mem + pte_pa, 8);
                printf("  lvl%d table_pa=%llx desc=%llx\n", lvl,
                       (unsigned long long)table, (unsigned long long)d);
                if (lvl == 2) l2_page_pa = table;
                if (lvl == 3) l3_page_pa = table;
                if (!(d & 1)) break;
                if (lvl != 3 && !(d & 2)) break;
                table = d & 0x0000FFFFFFFFF000ull;
            }
            printf("  watch: L2PT=%llx L3PT=%llx ptep_pa=%llx\n",
                   (unsigned long long)l2_page_pa,
                   (unsigned long long)l3_page_pa,
                   (unsigned long long)(l3_page_pa + (TGT_VA & 0xfff)));
            want_pt_watch = 1;
        }
    }
}

static void out_cb(const char *s, void *user) { (void)user; fputs(s, stdout); }

int main(int argc, char **argv) {
    unsigned long long budget = argc > 1 ? strtoull(argv[1], 0, 0) : 3000000000ull;
    FILE *f = fopen("build/Image", "rb");
    fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
    unsigned char *img = malloc(sz); if (fread(img, 1, sz, f) <= 0) return 1; fclose(f);
    f = fopen("build/board.dtb", "rb"); fseek(f, 0, SEEK_END); long dsz = ftell(f);
    fseek(f, 0, SEEK_SET);
    unsigned char *dtb = malloc(dsz); if (fread(dtb, 1, dsz, f) <= 0) return 1; fclose(f);
    f = fopen("build/rootfs.cpio.gz", "rb"); fseek(f, 0, SEEK_END); long isz = ftell(f);
    fseek(f, 0, SEEK_SET);
    unsigned char *ird = malloc(isz); if (fread(ird, 1, isz, f) <= 0) return 1; fclose(f);
    emu64 *e = emu64_new(0x44000000);
    emu64_on_output(e, out_cb, NULL);
    M = armemu_machine_default(e);
    emu64_set_step_hook(e, hook, e);
    /* mem_hook 污染形态捕捉（需要 pc，用静态上轮探针替代——此处只打 val） */
    emu64_set_mem_hook(e, mem_cb, NULL);
    uint64_t entry;
    if (armemu_boot_setup_initrd(e, img, sz, dtb, dsz, ird, isz, &entry) != 0) {
        printf("setup fail\n"); return 1;
    }
    setbuf(stdout, NULL); setbuf(stderr, NULL);
    (void)n_ptw; (void)pt_page_pa;
    int rc = emu64_run(e, entry, budget);
    printf("\n[rc=%d err=%d pc=%llx n2f=%d npoll=%d]\n",
           rc, emu64_last_error(e), (unsigned long long)e->pc, n_2f, n_poll);
    emu64_free(e);
    return 0;
}
