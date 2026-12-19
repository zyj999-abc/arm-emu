    .text
    .globl _start
_start:
    add  x0, x1, x2
    add  w0, w1, w2
    sub  x0, x1, x2
    sub  w0, w1, w2
    adc  x0, x1, x2
    adc  w0, w1, w2
    adcs x0, x1, x2
    adcs w0, w1, w2
    sbc  x0, x1, x2
    sbc  w0, w1, w2
    sbcs x0, x1, x2
    sbcs w0, w1, w2
    adds x0, x1, x2
    adds w0, w1, w2
    subs x0, x1, x2
    subs w0, w1, w2
    cmp  x1, x2
    mul  x0, x1, x2
    mul  w0, w1, w2
    umulh x0, x1, x2
    smulh x0, x1, x2
    madd x0, x1, x2, x3
    madd w0, w1, w2, w3
    msub x0, x1, x2, x3
    msub w0, w1, w2, w3
    udiv x0, x1, x2
    udiv w0, w1, w2
    sdiv x0, x1, x2
    sdiv w0, w1, w2
    lsl x0, x1, x2
    lsl w0, w1, w2
    lsr x0, x1, x2
    lsr w0, w1, w2
    asr x0, x1, x2
    asr w0, w1, w2
    ror x0, x1, x2
    ror w0, w1, w2
    csel  x0, x1, x2, eq
    csel  w0, w1, w2, ne
    csinc x0, x1, x2, eq
    csinv x0, x1, x2, eq
    csneg x0, x1, x2, eq
    and  x0, x1, x2
    orr  x0, x1, x2
    eor  x0, x1, x2
    bic  x0, x1, x2
    bics x0, x1, x2
    and  w0, w1, w2
    orr  w0, w1, w2
    eor  w0, w1, w2
    bic  w0, w1, w2
    bics w0, w1, w2
