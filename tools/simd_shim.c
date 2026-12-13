/* simd_shim.c — TD-03：为差分测试暴露内核向量寄存器文件（不改 core/）
 *
 * core/arm64.h 未导出 V0-V31，ctypes 无法读取内核侧 SIMD 结果。
 * 本文件仅新增导出函数，与 core 源码 一起编入 build/libsimdshim.so；
 * difftest.py 用该 .so 替代 libarmemu.so（同一份 core 源码，行为一致）。
 */
#include <stdint.h>
#include <string.h>

#include "arm64_internal.h"

/* 拷贝 fregs[32][16] 到调用方缓冲（512 字节） */
void emu64_simd_dump(const emu64 *e, uint8_t *out) {
    if (!e || !out)
        return;
    memcpy(out, e->fregs, sizeof(e->fregs));
}

uint64_t emu64_fpcr_get(const emu64 *e) { return e ? e->fpcr : 0; }
uint64_t emu64_fpsr_get(const emu64 *e) { return e ? e->fpsr : 0; }
