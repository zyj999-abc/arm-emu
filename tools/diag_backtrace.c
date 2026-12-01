#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "arm64_internal.h"
static uint64_t rd(emu64 *e, uint64_t pa) {
    uint64_t v = 0;
    if (pa + 8 > e->memsz) return 0;
    for (int i = 0; i < 8; i++) v |= (uint64_t)e->mem[pa + i] << (8 * i);
    return v;
}
static void hook(void *user) {
    emu64 *e = user;
    if (e->pc == 0xffff800008cb8fe8ull) {   /* panic+0 */
        uint64_t fp = e->x[29];
        printf("[panic] fp=%llx lr=%llx\n", (unsigned long long)fp, (unsigned long long)e->x[30]);
        for (int k = 0; k < 10 && fp; k++) {
            uint64_t pa = fp - 0xffff800008000000ull + 0x40000000ull;
            uint64_t nfp = rd(e, pa), lr = rd(e, pa + 8);
            printf("[frame%d] fp=%llx lr=%llx\n", k, (unsigned long long)fp, (unsigned long long)lr);
            fp = nfp;
        }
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
    emu64_run(e, entry, 100000000ull);
    return 0;
}
