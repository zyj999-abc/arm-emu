/* boot.c — L3.1 引导协议层
 *
 * 职责（对应 ARM64 Linux 启动协议）：
 *   1. 解析 Image 头（magic "ARM\x64"@0x38、text_offset@0x08、image_size@0x10）
 *   2. 按 text_offset 将 Image 装入客户机 RAM（当前平坦模型 RAM 基址 = 0）
 *   3. 放置 DTB 并设置启动寄存器：x0=DTB 物理地址，x1..x3=0
 *   4. 以 EL2、DAIF 全屏蔽状态启动内核（内核或测试内核自行完成 EL2→EL1 降落）
 */
#include <stdint.h>
#include <stddef.h>
#include <string.h>

#include "arm64.h"
#include "arm64_internal.h"

#define ARM64_IMAGE_MAGIC   0x644D5241u   /* "ARM\x64" 小端 u32 */
#define ARMEMU_DTB_ALIGN    4096

int armemu_boot_parse_image(const uint8_t *img, size_t size, armemu_image_info *out) {
    if (!img || !out) return -1;
    /* 头字段至少需要到 0x38+4 */
    if (size < 0x40) return -1;
    uint32_t magic = 0;
    for (int i = 0; i < 4; i++) magic |= (uint32_t)img[0x38 + i] << (8 * i);
    if (magic != ARM64_IMAGE_MAGIC) return -1;
    uint64_t text_offset = 0, image_size = 0;
    for (int i = 0; i < 8; i++) {
        text_offset |= (uint64_t)img[0x08 + i] << (8 * i);
        image_size  |= (uint64_t)img[0x10 + i] << (8 * i);
    }
    out->text_offset = text_offset;
    out->image_size  = image_size ? image_size : size;
    out->entry       = text_offset;   /* 平坦 RAM 基址 0 */
    return 0;
}

/* 返回内核入口（= text_offset）；失败返回 0（注意 text_offset 可为 0，
 * 因此调用方先用 parse 校验再调用本函数）。 */
uint64_t armemu_boot_setup(emu64 *e, const uint8_t *img, size_t size,
                           const uint8_t *dtb, size_t dtb_size) {
    if (!e || !img || !dtb) return 0;
    armemu_image_info info;
    if (armemu_boot_parse_image(img, size, &info) != 0) return 0;
    if (info.text_offset + size > e->memsz) return 0;

    /* Image 装载到 RAM 基址 + text_offset */
    memcpy(e->mem + info.text_offset, img, size);

    /* DTB 放在 Image 之后第一个 4K 对齐处 */
    uint64_t dtb_addr = ((info.text_offset + size + ARMEMU_DTB_ALIGN - 1)
                         & ~(uint64_t)(ARMEMU_DTB_ALIGN - 1));
    if (dtb_addr + dtb_size > e->memsz) return 0;
    memcpy(e->mem + dtb_addr, dtb, dtb_size);

    /* 启动寄存器：x0=DTB，x1..x3=0 */
    e->x[0] = dtb_addr;
    e->x[1] = 0;
    e->x[2] = 0;
    e->x[3] = 0;

    /* 从 EL2 启动，中断/调试异常全屏蔽（内核期望的干净状态） */
    e->el = 2;
    e->sp[2] = e->memsz;
    e->daif = 0xF;
    e->nzcv = 0;
    return info.entry;
}
