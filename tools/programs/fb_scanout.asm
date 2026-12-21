// fb_scanout.asm — 波35：framebuffer 扫描区 + MMIO 寄存器内容验证（裸机）
// 目的：不依赖 Android，直接证明 DEV-05 的扫描区可写、PANESTART/VSYNC 可访问，
//       宿主可用 emu64_mem() 读回像素（D1「能出画」链路的第一段）。
// 扫描区 GPA=0x5F00_0000，1280x720 XRGB8888 = 0x384000 B（docs/design/devices.md §4.2）。
// MMIO 窗 0x0A00_5000：0x18 PANESTART(u64)、0x20 VSYNC(u32 W1C 语义)。
.org 0x1000
    movz x0, #0x5f00, lsl #16        // x0 = 0x5F00_0000 扫描区基址
    movz x1, #0x38, lsl #16
    movk x1, #0x4000                 // x1 = 0x38_4000 = 1280*720*4
    add  x1, x0, x1                  // x1 = 扫描区末尾
    add  x2, x0, xzr                 // x2 = 当前写指针（asm.py 无 mov 别名）
fill:
    str  x2, [x2]                    // 以地址本身为图案（8B 对齐递增）
    add  x2, x2, #8
    cmp  x2, x1
    b.ne fill
    movz x3, #0x0a00, lsl #16        // 0x0A00_0000
    movk x3, #0x5000                 // x3 = 0x0A00_5000 寄存器窗
    str  x0, [x3, #0x18]             // FB_PANESTART = 扫描区 GPA
    movz w4, #1
    str  w4, [x3, #0x20]             // FB_VSYNC 写 1（请求 vblank）
    ldr  w5, [x3, #0x00]             // FB_MAGIC -> w5（供宿主核验）
    ldr  w6, [x3, #0x08]             // FB_STATUS -> w6
    movz x0, #0x18                   // SYS_EXIT（semihosting 停机）
    svc  #0
