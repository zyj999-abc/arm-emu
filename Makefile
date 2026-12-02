# arm-emu 构建与测试
# 说明：本机 clang 同时充当 x86 主机编译器与 aarch64 交叉汇编器（编码基准来源）。
CC      ?= clang
CFLAGS  ?= -std=c11 -O1 -g -Wall -Wextra
LDFLAGS ?=

CORE    := core/arm64.c core/machine.c core/boot.c
HDRS    := core/arm64.h core/arm64_internal.h core/machine.h
TESTBIN := build/test_core
LIB     := build/libarmemu.so
CLI     := build/armemu

.PHONY: all test diff enc check cli boottest dtb clean
all: $(TESTBIN) $(LIB)

$(TESTBIN): $(CORE) tests/test_core.c core/arm64.h
	$(CC) $(CFLAGS) -o $@ $(CORE) tests/test_core.c $(LDFLAGS)

$(LIB): $(CORE) core/arm64.h
	$(CC) $(CFLAGS) -fPIC -shared -o $@ $(CORE)

# 注意：cgo 需要 CGO_ENABLED=1 且本机无 gcc，用 clang 作为 C 编译器
$(CLI): $(LIB) cli/main.go cli/go.mod
	CGO_ENABLED=1 CC=$(CC) sh -c 'cd cli && go build -o ../$(CLI) .'

cli: $(CLI)

test: $(TESTBIN)
	./$(TESTBIN)

diff: $(LIB)
	python3 tools/difftest.py

enc:
	python3 tools/enc_conformance.py

check: test diff enc dtb
	python3 tools/fdt_check.py
	$(CC) $(CFLAGS) -I. -o build/test_memguard $(CORE) tests/test_memguard.c && ./build/test_memguard

# ---- L3.1 引导协议层验收 ----
DTB      := build/board.dtb
TESTIMG  := build/test_kernel.bin

dtb: $(DTB)
$(DTB): tools/mkdtb.py
	python3 tools/mkdtb.py -o $(DTB)

$(TESTIMG): tests/boot_test.S tools/linkbin.py
	clang --target=aarch64-linux-gnu -c tests/boot_test.S -o build/boot_test.o
	python3 tools/linkbin.py build/boot_test.o $(TESTIMG) --base 0x80000

build/test_boot: core/arm64.c core/machine.c core/boot.c tests/test_boot.c core/arm64.h
	$(CC) $(CFLAGS) -Icore -o $@ core/arm64.c core/machine.c core/boot.c tests/test_boot.c $(LDFLAGS)

# 验收：测试内核引导（头解析+DTB+EL2→EL1降落+UART） + 真实 Image 头解析
boottest: build/test_boot $(TESTIMG) $(DTB)
	./build/test_boot $(TESTIMG) $(DTB) > build/boottest.log 2>&1 || { cat build/boottest.log; exit 1; }
	./build/test_boot build/Image $(DTB) --parse-only >> build/boottest.log 2>&1 || { cat build/boottest.log; exit 1; }
	cat build/boottest.log

clean:
	rm -f $(TESTBIN) $(LIB) $(CLI) build/*.o build/*.bin $(DTB)
