# arm-emu 构建与测试
# 说明：本机 clang 同时充当 x86 主机编译器与 aarch64 交叉汇编器（编码基准来源）。
CC      ?= clang
CFLAGS  ?= -std=c11 -O1 -g -Wall -Wextra
LDFLAGS ?= -lm

# ---- 引导装载契约（唯一可调参数；须与 core/arm64.h 默认值一致）----
# Image 装载地址 = BOOT_PHYS_BASE + Image 头 text_offset
# DTB /memory size = BOOT_MEM_MB，后备 memsz >= PHYS_BASE + DRAM_SIZE
# 波9 DEV-03：DRAM 默认 64MiB → 1GiB（后备内存相应取 0x8400_0000，见 cli/boot_run）
BOOT_PHYS_BASE ?= 0x40000000
BOOT_MEM_MB    ?= 1024
ARMEMU_CPPFLAGS = -DARMEMU_PHYS_BASE=$(BOOT_PHYS_BASE) -DARMEMU_DRAM_MB=$(BOOT_MEM_MB)

CORE    := core/arm64.c core/machine.c core/boot.c core/virtio.c core/virtio_net.c
HDRS    := core/arm64.h core/arm64_internal.h core/machine.h core/virtio.h
TESTBIN := build/test_core
LIB     := build/libarmemu.so
CLI     := build/armemu

.PHONY: all test test_virtio diff enc check android_check cli boottest dtb audit clean
all: $(TESTBIN) $(LIB)

$(TESTBIN): $(CORE) tests/test_core.c $(HDRS)
	$(CC) $(CFLAGS) $(ARMEMU_CPPFLAGS) -o $@ $(CORE) tests/test_core.c $(LDFLAGS)

$(LIB): $(CORE) $(HDRS)
	$(CC) $(CFLAGS) $(ARMEMU_CPPFLAGS) -fPIC -shared -o $@ $(CORE) $(LDFLAGS)

# 注意：cgo 需要 CGO_ENABLED=1 且本机无 gcc，用 clang 作为 C 编译器
$(CLI): $(LIB) cli/main.go cli/go.mod
	CGO_ENABLED=1 CC=$(CC) sh -c 'cd cli && go build -o ../$(CLI) .'

cli: $(CLI)

test: $(TESTBIN)
	./$(TESTBIN)

test_virtio: build/test_virtio
	./build/test_virtio

diff: $(LIB)
	BOOT_MEM_MB=$(BOOT_MEM_MB) python3 tools/difftest.py

enc:
	python3 tools/enc_conformance.py

check: test test_virtio diff enc dtb android_check
	BOOT_MEM_MB=$(BOOT_MEM_MB) python3 tools/fdt_check.py
	$(CC) $(CFLAGS) $(ARMEMU_CPPFLAGS) -I. -o build/test_memguard $(CORE) tests/test_memguard.c $(LDFLAGS) && ./build/test_memguard

# ---- 波11 L4b：Android boot/vendor_boot/init_boot 协议层验收 ----
# 全部合成镜像，不依赖外部资产；make check 回归时无需联网。
build/test_bootimg: $(CORE) tests/test_bootimg.c $(HDRS)
	$(CC) $(CFLAGS) $(ARMEMU_CPPFLAGS) -Icore -o $@ core/arm64.c core/machine.c core/boot.c core/virtio.c core/virtio_net.c tests/test_bootimg.c $(LDFLAGS)

android_check: build/test_bootimg $(DTB)
	python3 tools/android/bootimg.py selftest
	./build/test_bootimg $(DTB)
	# 波35：fb 扫描区端到端（guest 写 + MMIO 寄存器 + 宿主读回出图）
	python3 tools/asm.py tools/programs/fb_scanout.asm -o build/fb_scanout.bin
	python3 tools/android/fb_dump.py --bin build/fb_scanout.bin --out build/fb_scanout.ppm

# 波10：virtio-mmio transport + 宿主 NIC/NAT 后端单测
build/test_virtio: $(CORE) tests/test_virtio.c $(HDRS)
	$(CC) $(CFLAGS) $(ARMEMU_CPPFLAGS) -Icore -o $@ $(CORE) tests/test_virtio.c $(LDFLAGS)

# ---- L3.1 引导协议层验收 ----
DTB      := build/board.dtb
TESTIMG  := build/test_kernel.bin

dtb: $(DTB)
$(DTB): tools/mkdtb.py
	python3 tools/mkdtb.py -o $(DTB) --mem-mb $(BOOT_MEM_MB)

# 链接基址由 linkbin 从 Image 头 text_offset 自动推导为 PHYS_BASE+text_offset
$(TESTIMG): tests/boot_test.S tools/linkbin.py
	clang --target=aarch64-linux-gnu -c tests/boot_test.S -o build/boot_test.o
	python3 tools/linkbin.py build/boot_test.o $(TESTIMG) --phys-base $(BOOT_PHYS_BASE)

build/test_boot: $(CORE) tests/test_boot.c $(HDRS)
	$(CC) $(CFLAGS) $(ARMEMU_CPPFLAGS) -Icore -o $@ core/arm64.c core/machine.c core/boot.c core/virtio.c core/virtio_net.c tests/test_boot.c $(LDFLAGS)

# 验收：测试内核引导（头解析+DTB+EL2→EL1降落+UART） + 真实 Image 头解析。
# build/Image 为外部资产（.gitignore）：缺失时明确记录并跳过第二阶段，不静默失败。
boottest: build/test_boot $(TESTIMG) $(DTB)
	./build/test_boot $(TESTIMG) $(DTB) > build/boottest.log 2>&1 || { cat build/boottest.log; exit 1; }
	@if [ -f build/Image ]; then \
		./build/test_boot build/Image $(DTB) --parse-only >> build/boottest.log 2>&1 || { cat build/boottest.log; exit 1; }; \
	else \
		echo "SKIP: build/Image 缺失，跳过真实 Image 头解析阶段" | tee -a build/boottest.log; \
	fi
	cat build/boottest.log

# ---- M7 复现/验收入口：干净 checkout 下一键跑 check && boottest 并汇总 ----
audit:
	@tools/acceptance.sh

clean:
	rm -f $(TESTBIN) $(LIB) $(CLI) build/*.o build/*.bin $(DTB)
