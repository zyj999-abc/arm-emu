/* diag_memblock.c — 在 early_pgtable_alloc 返回点 dump memblock 状态（r13）
 *
 * 观测点：early_pgtable_alloc @VA 0xffff800009669a1c（Image 偏移 0x1669a1c），
 * bl memblock_phys_alloc_range @0x1669a44（x0..x3=0x1000,0x1000,0,1），
 * 返回判定 0x1669a48 cbnz x0。
 * memblock 全局变量 @VA 0xffff800009d8cc18（System.map），布局（6.1）：
 *   struct memblock { bool bottom_up; phys_addr_t current_limit;
 *                     memblock_type memory; memblock_type reserved; };
 *   struct memblock_type { unsigned long cnt,max; phys_addr_t total_size;
 *                          struct memblock_region *regions; char *name; }; // 40B
 *   struct memblock_region { phys_addr_t base,size; unsigned long flags; }; // 24B
 * 编译：clang -g -O1 -I core -I tools -o build/diag_memblock tools/diag_memblock.c \
 *       core/arm64.c core/machine.c core/boot.c
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "arm64_internal.h"

static uint64_t rd64(emu64 *e, uint64_t pa) {
    uint64_t v = 0;
    if (pa + 8 > e->memsz) return 0;
    for (int i = 0; i < 8; i++) v |= (uint64_t)e->mem[pa + i] << (8 * i);
    return v;
}
static int va2pa_dbg = 0;
static uint64_t va2pa(emu64 *e, uint64_t va) {
    uint64_t root = (va >> 48) ? e->ttbr1_el1 : e->ttbr0_el1;
    root &= 0xFFFFFFFFF000ull;
    if (!root) return 0;
    static const int shifts[4] = {39, 30, 21, 12};
    uint64_t table = root;
    int dbg = va2pa_dbg < 3 && va == 0xfffffbfffdd6e000ull;
    for (int lvl = 0; lvl < 4; lvl++) {
        uint64_t off = table + ((va >> shifts[lvl]) & 0x1FF) * 8;
        if (off + 8 > e->memsz) return 0;
        uint64_t desc = rd64(e, off);
        if (dbg) { printf("[v2p] L%d ent=%llx desc=%llx\n", lvl, (unsigned long long)off, (unsigned long long)desc); va2pa_dbg++; }
        if (!(desc & 1)) return 0;
        if (lvl == 3 || !(desc & 2)) {
            int bb = (lvl == 0) ? 12 : shifts[lvl];
            return (desc & (~0ull << bb) & 0x0000FFFFFFFFFFFFFull) | (va & ((1ull << bb) - 1));
        }
        table = desc & 0x0000FFFFFFFFF000ull;
    }
    return 0;
}
/* 内核数据 VA→Image 偏移读取（先试 mmu 翻译，再试线性映射换算） */
static uint64_t krd(emu64 *e, uint64_t kva) {
    uint64_t pa = va2pa(e, kva);
    if (!pa) pa = kva - 0xffff800008000000ull + 0x40000000ull;
    if (pa + 8 > e->memsz) { printf("  [krd oob pa=%llx]\n", (unsigned long long)pa); return 0; }
    return rd64(e, pa);
}
static void dump_memblock(emu64 *e, const char *tag) {
    uint64_t mb = 0xffff800009d8cc18ull;
    uint64_t bottom_up = krd(e, mb);
    uint64_t cur_limit = krd(e, mb + 8);
    printf("[%s] memblock: bottom_up=%llu current_limit=0x%llx\n",
           tag, (unsigned long long)bottom_up, (unsigned long long)cur_limit);
    const char *names[2] = {"memory", "reserved"};
    for (int t = 0; t < 2; t++) {
        uint64_t base = mb + 16 + 40 * t;
        uint64_t cnt = krd(e, base), max = krd(e, base + 8);
        uint64_t total = krd(e, base + 16), regions = krd(e, base + 24);
        printf("[%s] %s: cnt=%llu max=%llu total_size=0x%llx regions=0x%llx\n",
               tag, names[t], (unsigned long long)cnt, (unsigned long long)max,
               (unsigned long long)total, (unsigned long long)regions);
        if (cnt > 128) { printf("  cnt insane, skip\n"); continue; }
        for (uint64_t i = 0; i < cnt; i++) {
            uint64_t rva = regions + i * 24;
            uint64_t rb = krd(e, rva), rs = krd(e, rva + 8), rf = krd(e, rva + 16);
            printf("  [%llu] base=0x%llx size=0x%llx flags=%llx\n",
                   (unsigned long long)i, (unsigned long long)rb,
                   (unsigned long long)rs, (unsigned long long)rf);
        }
    }
}
static int dumped = 0;
static int prop_calls = 0;
static int scan_bl = 0;
static int scan_pc_dbg = 0;
static int fop_logs = 0;
static uint64_t last_desc = 0;
static int desc_hits = 0;
static uint8_t *g_img; static long g_imgsz;
static void kstr(emu64 *e, uint64_t kva, char *out, int n) {
    uint64_t pa = va2pa(e, kva);
    if (!pa) pa = kva - 0xffff800008000000ull + 0x40000000ull;
    if (pa == 0 || pa + n > e->memsz) { out[0] = 0; return; }
    memcpy(out, e->mem + pa, n - 1); out[n - 1] = 0;
}
static void hook(void *user) {
    emu64 *e = user;
    uint32_t low = (uint32_t)e->pc;
    /* 监视 fixmap FDT L2 描述符 0x41f71f70 的写入者 */
    {
        uint64_t desc = rd64(e, 0x41f71f70ull);
        if (desc != last_desc) {
            if (desc_hits < 20)
                printf("[pte-watch] desc=%llx pc=%llx\n",
                       (unsigned long long)desc, (unsigned long long)e->pc);
            last_desc = desc;
            desc_hits++;
        }
    }
    /* scan_memory 函数体内（Image 偏移 0x16c2358..0x16c2560）逐条 bl 记录 */
    {
        uint64_t pa = va2pa(e, e->pc), off;
        if (pa) off = pa - 0x40000000ull;
        else if (e->pc >> 48) off = e->pc - 0xffff800008000000ull;
        else off = e->pc - 0x40000000ull;   /* PA 形式 pc */
        if (off >= 0x16c2358ull && off < 0x16c2560ull && off + 4 <= g_imgsz) {
            uint64_t off = pa - 0x40000000ull;
            if (scan_pc_dbg < 10) {
                uint32_t pi = 0;
                for (int i = 0; i < 4; i++) pi |= (uint32_t)g_img[off + i] << (8 * i);
                printf("[scan_pc] pc=%llx pa=%llx insn=%08x\n",
                       (unsigned long long)e->pc, (unsigned long long)pa, pi);
                scan_pc_dbg++;
            }
            uint32_t insn = 0;
            for (int i = 0; i < 4; i++) insn |= (uint32_t)g_img[off + i] << (8 * i);
            if ((insn >> 26) == 0x25 && scan_bl < 40) {  /* bl */
                int64_t boff = (int64_t)(insn & 0x3FFFFFF) << 6 >> 6;
                printf("[scan_bl] at %llx x0=%llx x1=%llx -> %llx\n",
                       (unsigned long long)off, (unsigned long long)e->x[0],
                       (unsigned long long)e->x[1],
                       (unsigned long long)(off + boff * 4));
                scan_bl++;
            }
        }
    }
    /* fdt_getprop @VA 0x8c923f4：x1=node x2=name x3=lenp */
    if ((e->pc & 0xFFFFFF) == 0xc923f4ull && prop_calls < 200) {
        char nm[64]; kstr(e, e->x[2], nm, sizeof nm);
        printf("[fdt_getprop] node=%llx name=%s\n",
               (unsigned long long)e->x[1], nm);
        prop_calls++;
    }
    /* fdt_offset_ptr @VA 0x8c90db0：入口参数与错误出口 */
    if ((e->pc & 0xFFFFFF) == 0xc90db0ull && fop_logs < 60) {
        printf("[fdt_off_ptr] off=%d len=%u sctlrM=%d ttbr1=%llx pc=%llx\n",
               (int)e->x[1], (unsigned)e->x[2], (int)(e->sctlr_el1 & 1),
               (unsigned long long)e->ttbr1_el1, (unsigned long long)e->pc);
        fop_logs++;
    }
    if ((e->pc & 0xFFFFFF) == 0xc90e24ull && fop_logs < 60) {
        printf("[fdt_off_ptr] NULL-return x30=%llx\n", (unsigned long long)e->x[30]);
        fop_logs++;
    }
    /* fdt_next_tag: 0xc90e58=首次取 ptr 后（x0=ptr）；0xc90e60=读 tag 后（w3=raw tag） */
    { uint32_t l2 = e->pc & 0xFFFFFF;
      if (l2 == 0xc90e58ull || l2 == 0xc90e60ull) {
        printf("[next_tag] @%x x0=%llx w3=%08x\n", l2,
               (unsigned long long)e->x[0], (unsigned)e->x[3]);
      } }
    if ((e->pc & 0xFFFFFF) == 0xc91020ull)
        printf("[fdt_next_node] enter fdt=%llx node=%d\n",
               (unsigned long long)e->x[0], (int)e->x[1]);
    /* fdt_first_subnode 返回后 @Image 0x16c23ac：x0=首个子节点偏移 */
    if ((e->pc & 0xFFFFFF) == 0x6c23acull)
        printf("[first_subnode ret] x0=%d\n", (int)e->x[0]);
    /* fdt_next_node 内 fdt_next_tag 各返回点：w0=tag */
    { uint32_t l = e->pc & 0xFFFFFF;
      if (l == 0xc91064ull || l == 0xc9106cull || l == 0xc91090ull || l == 0xc91098ull)
        printf("[next_tag] ret@%x tag=%d\n", l, (int)e->x[0]); }
    if ((e->pc & 0xFFFFFF) == 0x6c1a64ull)
        printf("[dt_mem_next_cell] s=%d pp=%llx\n", (int)e->x[0], (unsigned long long)e->x[1]);
    /* 解析层入口：early_init_dt_scan_memory @VA 0x96c2358 */
    if ((e->pc & 0xFFFFFF) == 0x6c2358ull) {
        printf("[scan_memory] enter x0=%llx x1=%llx\n",
               (unsigned long long)e->x[0], (unsigned long long)e->x[1]);
        uint64_t fdt_va = 0xfffffbfffdd6e000ull;
        uint64_t fdt_pa = va2pa(e, fdt_va);
        printf("[fdt-dump] va=%llx pa=%llx: ", (unsigned long long)fdt_va,
               (unsigned long long)fdt_pa);
        /* 逐级遍历 dump：TTBR1 → L0..L3 描述符 */
        {
            static const int shifts[4] = {39, 30, 21, 12};
            uint64_t table = e->ttbr1_el1 & 0xFFFFFFFFF000ull;
            printf("\n[walk] ttbr1=%llx\n", (unsigned long long)e->ttbr1_el1);
            for (int lvl = 0; lvl < 4 && table; lvl++) {
                uint64_t ent = table + ((fdt_va >> shifts[lvl]) & 0x1FF) * 8;
                uint64_t desc = rd64(e, ent);
                printf("[walk] L%d ent@%llx desc=%llx\n", lvl,
                       (unsigned long long)ent, (unsigned long long)desc);
                if (!(desc & 1)) break;
                table = (desc & 2) ? (desc & 0x0000FFFFFFFFF000ull) : 0;
                if (lvl == 3 || !(desc & 2)) break;
            }
        }
        printf("[fdt-dump] va=%llx pa=%llx: ", (unsigned long long)fdt_va,
               (unsigned long long)fdt_pa);
        printf("[fdt-pa-dump] PA 0x41f6e000: ");
        {
            uint64_t p2 = 0x41f6e000ull;
            if (p2 + 64 < e->memsz)
                for (int i = 0; i < 64; i++) printf("%02x", e->mem[p2 + i]);
            else printf("<oob>");
            printf("\n");
        }
        if (fdt_pa && fdt_pa + 64 < e->memsz) {
            for (int i = 0; i < 64; i++) printf("%02x", e->mem[fdt_pa + i]);
        } else printf("<translation failed / oob>");
        printf("\n");
    }
    /* 解析层入口：early_init_dt_add_memory_arch @VA 0x96c22f0（base=x0,size=x1） */
    if ((e->pc & 0xFFFFFF) == 0x6c22f0ull)
        printf("[dt_add_memory] base=%llx size=%llx\n",
               (unsigned long long)e->x[0], (unsigned long long)e->x[1]);
    /* memblock_add 入口 @VA 0x8338930 */
    if ((e->pc & 0xFFFFFF) == 0x338930ull)
        printf("[memblock_add] base=%llx size=%llx\n",
               (unsigned long long)e->x[0], (unsigned long long)e->x[1]);
    /* 返回判定点：VA 形式 0x09669a48 或 PA 形式 0x41669a48 */
    if (low == 0x09669a48u || e->pc == 0x41669a48ull) {
        printf("[early_pgtable_alloc ret] x0=%llx pc=%llx\n",
               (unsigned long long)e->x[0], (unsigned long long)e->pc);
        dump_memblock(e, "ret");
        if (++dumped >= 5) { printf("[stop after 5 dumps]\n"); exit(0); }
    }
}
int main(void) {
    FILE *f = fopen("build/Image", "rb");
    fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
    uint8_t *img = malloc(sz); if (fread(img, 1, sz, f) <= 0) return 1; fclose(f);
    g_img = img; g_imgsz = sz;
    f = fopen("build/board.dtb", "rb"); fseek(f, 0, SEEK_END); long dsz = ftell(f); fseek(f, 0, SEEK_SET);
    uint8_t *dtb = malloc(dsz); if (fread(dtb, 1, dsz, f) <= 0) return 1; fclose(f);
    emu64 *e = emu64_new(0x44000000);
    emu64_on_output(e, NULL, NULL);
    uint64_t entry;
    if (armemu_boot_setup(e, img, sz, dtb, dsz, &entry) != 0) { printf("setup fail\n"); return 1; }
    emu64_set_step_hook(e, hook, e);
    int rc = emu64_run(e, entry, 400000000ull);
    printf("[rc=%d err=%d]\n", rc, emu64_last_error(e));
    return 0;
}
