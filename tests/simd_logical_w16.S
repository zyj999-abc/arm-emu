.text
.global _start
_start:
    and v0.16b, v1.16b, v2.16b
    orr v2.16b, v2.16b, v16.16b
    eor v3.16b, v4.16b, v5.16b
    bic v6.16b, v7.16b, v8.16b
    orn v9.16b, v10.16b, v11.16b
    and v12.8b, v13.8b, v14.8b
    orr v15.8b, v16.8b, v17.8b
    eor v18.8b, v19.8b, v20.8b
    bic v21.8b, v22.8b, v23.8b
    orn v24.8b, v25.8b, v26.8b
