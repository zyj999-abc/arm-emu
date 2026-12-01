// uart_poll：经 PL011 UART0 轮询打印 "UART OK\n"
.org 0x1000
movz x0, #0x0900, lsl #16     // UART0 基址 0x09000000
movz w1, #85                  // 'U'
str w1, [x0]
movz w1, #65                  // 'A'
str w1, [x0]
movz w1, #82                  // 'R'
str w1, [x0]
movz w1, #84                  // 'T'
str w1, [x0]
movz w1, #32                  // ' '
str w1, [x0]
movz w1, #79                  // 'O'
str w1, [x0]
movz w1, #75                  // 'K'
str w1, [x0]
movz w1, #10                  // '\n'
str w1, [x0]
movz x0, #0x18
svc #0
