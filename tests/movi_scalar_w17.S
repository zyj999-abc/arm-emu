.text
.global _start
_start:
    /* 波17：init FirstStageMount 之后的 libbase 路径实测编码基准。
     * movi d0,#0xffffffff → 0x2F00E5E0；movi d1,#0 → 0x2F00E400。 */
    movi d0, #0xffffffff
    movi d1, #0
