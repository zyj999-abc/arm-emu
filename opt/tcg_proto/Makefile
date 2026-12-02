# opt/tcg_proto — A 线翻译层原型（独立构建）
CC      ?= cc
CFLAGS  ?= -O2 -Wall -Wextra -std=c11
BIN     = difftest bench

all: $(BIN)

tcg_proto.o: tcg_core.c tcg_jit.c tcg_proto.h
	$(CC) $(CFLAGS) -c tcg_core.c -o tcg_core.o
	$(CC) $(CFLAGS) -c tcg_jit.c -o tcg_jit.o

difftest: tcg_proto.h tcg_core.o tcg_jit.o difftest.c
	$(CC) $(CFLAGS) tcg_core.o tcg_jit.o difftest.c -o difftest

bench: tcg_proto.h tcg_core.o tcg_jit.o bench.c
	$(CC) $(CFLAGS) tcg_core.o tcg_jit.o bench.c -o bench

%.bin: %.asm
	python3 ../../tools/asm.py $< -o $@

TESTBINS = dt_sum.bin dt_fib.bin dt_mem.bin

test: $(TESTBINS) difftest
	./difftest dt_sum.bin dt_fib.bin dt_mem.bin

bench-all: $(TESTBINS) bench
	./bench bench_sum.bin
	./bench dt_fib.bin

clean:
	rm -f $(BIN) *.o *.bin

.PHONY: all test bench-all clean
