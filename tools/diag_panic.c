#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "arm64_internal.h"
static uint64_t va2pa(emu64 *e, uint64_t va) {
    uint64_t root = (va >> 48) ? e->ttbr1_el1 : e->ttbr0_el1;
    root &= 0xFFFFFFFFF000ull;
    if (!root) return 0;
    static const int shifts[4] = {39, 30, 21, 12};
    uint64_t table = root;
    for (int lvl = 0; lvl < 4; lvl++) {
        uint64_t off = table + ((va >> shifts[lvl]) & 0x1FF) * 8;
        if (off + 8 > e->memsz) return 0;
        uint64_t desc = 0;
        for (int i = 0; i < 8; i++) desc |= (uint64_t)e->mem[off + i] << (8 * i);
        if (!(desc & 1)) return 0;
        if (lvl == 3 || !(desc & 2)) {
            int bb = (lvl == 0) ? 12 : shifts[lvl];
            return (desc & (~0ull << bb) & 0x0000FFFFFFFFFFFFFull) | (va & ((1ull << bb) - 1));
        }
        table = desc & 0x0000FFFFFFFFF000ull;
    }
    return 0;
}
static void hook(void *user) {
    emu64 *e = user;
    if (e->pc == 0xffff800008cb8fe8ull) {   /* panic+0 */
        uint64_t x0 = e->x[0];
        uint64_t pa = va2pa(e, x0) & 0xFFFFFFFFFFFFull;
        char buf[200] = {0};
        if (pa && pa + 199 < e->memsz) memcpy(buf, e->mem + pa, 199);
        printf("[panic] x0=%llx pa=%llx msg=%s\n", (unsigned long long)x0,
               (unsigned long long)pa, buf);
    }
}
int main(void) {
    FILE *f = fopen("build/Image","rb");
    fseek(f,0,SEEK_END); long sz = ftell(f); fseek(f,0,SEEK_SET);
    uint8_t *img = malloc(sz); if(fread(img,1,sz,f)<=0) return 1; fclose(f);
    f = fopen("build/board.dtb","rb"); fseek(f,0,SEEK_END); long dsz=ftell(f); fseek(f,0,SEEK_SET);
    uint8_t *dtb = malloc(dsz); if(fread(dtb,1,dsz,f)<=0) return 1; fclose(f);
    emu64 *e = emu64_new(0x44000000);
    uint64_t entry;
    if (armemu_boot_setup(e, img, sz, dtb, dsz, &entry) != 0) { printf("setup fail\n"); return 1; }
    emu64_set_step_hook(e, hook, e);
    int rc = emu64_run(e, entry, 100000000ull);
    printf("[rc=%d err=%d]\n", rc, emu64_last_error(e));
    return 0;
}
