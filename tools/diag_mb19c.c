/* diag_mb19c.c — r19 深挖2：__next_mem_range_rev 内 x26 破坏点定位
 * 编译：clang -g -O1 -I core -I tools -o build/diag_mb19c tools/diag_mb19c.c \
 *       core/arm64.c core/machine.c core/boot.c
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "arm64_internal.h"

static int n = 0;
static void hook(void *user) {
    emu64 *e = user;
    if (n >= 40) return;
    uint32_t pc = (uint32_t)e->pc;
    switch (pc) {
    case 0x08337ddcu: /* stp x25,x26,[sp,#0x40] 前：入口 x26 */
        printf("call#%d enter x26=%llx smaddl_args\n", n, (unsigned long long)e->x[26]);
        break;
    case 0x08337e10u: /* smaddl x26,w25,w28,x1 */
        printf("  smaddl pre : w25=%08x w28=%08x x1=%llx\n",
               (unsigned)e->x[25], (unsigned)e->x[28], (unsigned long long)e->x[1]);
        break;
    case 0x08337e14u: /* smaddl 后 */
        printf("  smaddl post: x26=%llx (期望 w25(sx)*w28+x1)\n", (unsigned long long)e->x[26]);
        break;
    case 0x08337f08u: /* epilogue ldp x25,x26,[sp,#0x40] 前 */
        printf("  epilogue pre-restore x26=%llx\n", (unsigned long long)e->x[26]);
        break;
    case 0x08337f0cu: /* ldp x27,x28 后：x26 已恢复 */
        printf("  epilogue post-restore x26=%llx\n", (unsigned long long)e->x[26]);
        break;
    case 0x08337f18u: /* ret 前 */
        printf("  ret x26=%llx\n", (unsigned long long)e->x[26]);
        n++;
        break;
    }
}
int main(void) {
    FILE *f = fopen("build/Image", "rb");
    fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
    uint8_t *img = malloc(sz); if (fread(img, 1, sz, f) <= 0) return 1; fclose(f);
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
