// armemu-cli — arm-emu 的命令行前端（Go 层）
//
// 语言分工：CPU 内核是 C（性能关键、可移植 ABI），本文件是 Go 层的
// 加载/编排/输出；两者通过 cgo 直接链接同一个共享库，零序列化开销。
package main

/*
#cgo LDFLAGS: -L${SRCDIR}/../build -larmemu -Wl,-rpath,${SRCDIR}/../build
#include <stdlib.h>
#include <string.h>
#include "../core/arm64.h"
#include "../core/machine.h"

// —— semihosting 输出捕获 shim（避免从 Go 反向回调 C 的复杂度）——
// r27：环形缓冲保留**尾部** 8KB——启动日志前 8KB 恒为横幅/早期初始化，
// 截断后看不到末尾的 Run /init 等关键行（boot-r27a/b 实测教训）。
static char g_cap[8192];
static size_t g_len = 0;

static void armemu_cap_cb(const char *s, void *user) {
    (void)user;
    size_t n = strlen(s);
    if (n >= sizeof(g_cap) - 1) { s += n - (sizeof(g_cap) - 1); n = sizeof(g_cap) - 1; }
    if (g_len + n >= sizeof(g_cap)) {
        size_t keep = (g_len > n) ? g_len - n : 0;
        memmove(g_cap, g_cap + keep, g_len - keep);
        g_len -= keep;
    }
    memcpy(g_cap + g_len, s, n);
    g_len += n;
    g_cap[g_len] = 0;
}

static void armemu_setup_capture(emu64 *e) { emu64_on_output(e, armemu_cap_cb, NULL); }
static const char *armemu_get_capture(void) { return g_cap; }
static void armemu_reset_capture(void) { g_len = 0; g_cap[0] = 0; }
*/
import "C"

import (
	"encoding/json"
	"fmt"
	"os"
	"strconv"
	"unsafe"
)

type result struct {
	RC   int               `json:"rc"`
	PC   uint64            `json:"pc"`
	NZCV uint32            `json:"nzcv"`
	Regs map[string]uint64 `json:"regs,omitempty"`
	Out  string            `json:"out"`
	Err  int               `json:"err"`
}

func usage() {
	fmt.Fprintln(os.Stderr, `用法:
  armemu run <binary> [--base 0x1000] [--mem 1048576] [--max 1000000] [--regs]
    binary  原始机器码文件（如 tools/programs/*.asm 经 asm.py 汇编产物）
  --regs   额外打印所有寄存器
  armemu boot <Image> [--dtb build/board.dtb] [--initrd build/initramfs.cpio]
      [--disk raw.img] [--max 200000000] [--trace 10000]
    Image   arm64 Linux Image（头校验后按 text_offset 装载，x0=DTB，EL2 启动）
    --initrd initramfs cpio（放 DTB 后 2MB 对齐处，回填 /chosen linux,initrd-start/end）
    --disk  raw image 作为 virtio-blk 磁盘（/dev/vda，槽1 IRQ49；默认无后端 capacity=0）
  armemu androidboot <boot.img> [--vendor-boot vendor_boot.img] [--init-boot init_boot.img]
      [--dtb build/board.dtb] [--disk raw.img] [--disk2 raw2.img] [--disk3 raw3.img]
      [--max N] [--trace N]
    Android 引导协议：解析 ANDROID!/VNDRBOOT/init_boot，按 generic boot 布局
    组合 vendor_ramdisk||generic_ramdisk||bootconfig trailer 并装载内核+DTB。`)
	os.Exit(2)
}

func parseU64(s string) uint64 {
	v, err := strconv.ParseUint(s, 0, 64)
	if err != nil {
		fmt.Fprintln(os.Stderr, "参数解析失败:", s)
		usage()
	}
	return v
}

// androidBootCmd — 波11 L4b：Android boot/vendor_boot/init_boot 装载与启动
func androidBootCmd(args []string) {
	path := args[0]
	vendorPath, initPath, dtbPath, diskPath, disk2Path, disk3Path := "", "", "", "", "", ""
	maxInsns := uint64(200_000_000)
	traceEvery := uint64(0)
	for i := 1; i < len(args); i++ {
		switch args[i] {
		case "--vendor-boot":
			i++
			vendorPath = args[i]
		case "--init-boot":
			i++
			initPath = args[i]
		case "--dtb":
			i++
			dtbPath = args[i]
		case "--disk":
			i++
			diskPath = args[i]
		case "--disk2":
			i++
			disk2Path = args[i]
		case "--disk3":
			i++
			disk3Path = args[i]
		case "--max":
			i++
			maxInsns = parseU64(args[i])
		case "--trace":
			i++
			traceEvery = parseU64(args[i])
		default:
			usage()
		}
	}
	bootImg, err := os.ReadFile(path)
	if err != nil {
		fmt.Fprintln(os.Stderr, "读取失败:", err)
		os.Exit(1)
	}
	var vendorImg, initImg, dtb []byte
	if vendorPath != "" {
		vendorImg, err = os.ReadFile(vendorPath)
		if err != nil {
			fmt.Fprintln(os.Stderr, "读取 vendor_boot 失败:", err)
			os.Exit(1)
		}
	}
	if initPath != "" {
		initImg, err = os.ReadFile(initPath)
		if err != nil {
			fmt.Fprintln(os.Stderr, "读取 init_boot 失败:", err)
			os.Exit(1)
		}
	}
	if dtbPath != "" {
		dtb, err = os.ReadFile(dtbPath)
		if err != nil {
			fmt.Fprintln(os.Stderr, "读取 DTB 失败:", err)
			os.Exit(1)
		}
	}

	const (
		physBase     = uint64(0x40000000)
		dramSize     = uint64(1) << 30
		bootMemSlack = uint64(64) << 20
	)
	memsize := physBase + dramSize + bootMemSlack
	e := C.emu64_new(C.size_t(memsize))
	if e == nil {
		fmt.Fprintln(os.Stderr, "内存分配失败")
		os.Exit(1)
	}
	m := C.armemu_machine_default(e)
	defer func() { C.armemu_machine_free(m); C.emu64_free(e) }()
	if diskPath != "" {
		cdisk := C.CString(diskPath)
		rc := C.armemu_machine_blk_attach(m, cdisk)
		C.free(unsafe.Pointer(cdisk))
		if rc != 0 {
			fmt.Fprintln(os.Stderr, "virtio-blk 磁盘打开失败:", diskPath)
			os.Exit(1)
		}
	}
	if disk2Path != "" {
		cdisk2 := C.CString(disk2Path)
		rc := C.armemu_machine_blk2_attach(m, cdisk2)
		C.free(unsafe.Pointer(cdisk2))
		if rc != 0 {
			fmt.Fprintln(os.Stderr, "virtio-blk2 磁盘打开失败:", disk2Path)
			os.Exit(1)
		}
	}
	// 波44：第三盘 userdata/vdc（槽4，懒创建；需 DTB 含 virtio-blk@0a000800）
	if disk3Path != "" {
		cdisk3 := C.CString(disk3Path)
		rc := C.armemu_machine_blk3_attach(m, cdisk3)
		C.free(unsafe.Pointer(cdisk3))
		if rc != 0 {
			fmt.Fprintln(os.Stderr, "virtio-blk3(userdata) 磁盘打开失败:", disk3Path)
			os.Exit(1)
		}
	}

	cboot := C.CBytes(bootImg)
	defer C.free(cboot)
	var cvendor, cinit, cdtb uintptr
	if len(vendorImg) > 0 {
		cvendor = uintptr(C.CBytes(vendorImg))
		defer C.free(unsafe.Pointer(cvendor))
	}
	if len(initImg) > 0 {
		cinit = uintptr(C.CBytes(initImg))
		defer C.free(unsafe.Pointer(cinit))
	}
	if len(dtb) > 0 {
		cdtb = uintptr(C.CBytes(dtb))
		defer C.free(unsafe.Pointer(cdtb))
	}

	C.armemu_reset_capture()
	C.armemu_setup_capture(e)
	var entry C.uint64_t
	if C.armemu_boot_android_setup(e,
		(*C.uint8_t)(cboot), C.size_t(len(bootImg)),
		(*C.uint8_t)(unsafe.Pointer(cvendor)), C.size_t(len(vendorImg)),
		(*C.uint8_t)(unsafe.Pointer(cinit)), C.size_t(len(initImg)),
		(*C.uint8_t)(unsafe.Pointer(cdtb)), C.size_t(len(dtb)), &entry) != 0 {
		fmt.Fprintln(os.Stderr, "Android boot 镜像解析/装载失败")
		os.Exit(1)
	}
	fmt.Printf("androidboot: boot=%d vendor=%d init=%d dtb=%d entry=0x%x el2\n",
		len(bootImg), len(vendorImg), len(initImg), len(dtb), uint64(entry))
	if traceEvery > 0 {
		C.armemu_trace_every(e, C.uint(traceEvery))
	}
	rc := C.emu64_run(e, entry, C.uint64_t(maxInsns))
	res := result{
		RC:  int(rc),
		PC:  uint64(C.emu64_pc(e)),
		Out: C.GoString(C.armemu_get_capture()),
		Err: int(C.emu64_last_error(e)),
	}
	out, _ := json.MarshalIndent(res, "", "  ")
	fmt.Println(string(out))
	fmt.Print(res.Out)
}

// bootCmd — L3.2：装载真实 arm64 Linux Image + DTB 并启动
func bootCmd(args []string) {
	path := args[0]
	dtbPath, maxInsns := "", uint64(200_000_000)
	initrdPath, diskPath := "", ""
	traceEvery := uint64(0)
	/* 波9 DEV-03：后备内存 = PHYS_BASE + 1GiB DRAM + 64MiB 余量
	 * = 0x4000_0000 + 0x4000_0000 + 0x0400_0000 = 0x8400_0000。
	 * 必须 ≥ DTB /memory 顶（0x8000_0000），否则 boot.c RAM 守卫拒绝启动；
	 * backing 为 mmap(NORESERVE) 惰性分配，虚存大不等于 RSS 大。 */
	const (
		physBase     = uint64(0x40000000)
		dramSize     = uint64(1) << 30
		bootMemSlack = uint64(64) << 20
	)
	memsize := physBase + dramSize + bootMemSlack
	for i := 1; i < len(args); i++ {
		switch args[i] {
		case "--dtb":
			i++
			dtbPath = args[i]
		case "--initrd":
			i++
			initrdPath = args[i]
		case "--disk":
			i++
			diskPath = args[i]
		case "--max":
			i++
			maxInsns = parseU64(args[i])
		case "--mem":
			i++
			memsize = parseU64(args[i])
		case "--trace":
			i++
			traceEvery = parseU64(args[i])
		default:
			usage()
		}
	}
	img, err := os.ReadFile(path)
	if err != nil {
		fmt.Fprintln(os.Stderr, "读取失败:", err)
		os.Exit(1)
	}
	var dtb []byte
	if dtbPath != "" {
		if dtb, err = os.ReadFile(dtbPath); err != nil {
			fmt.Fprintln(os.Stderr, "读取 DTB 失败:", err)
			os.Exit(1)
		}
	}
	var initrd []byte
	if initrdPath != "" {
		if initrd, err = os.ReadFile(initrdPath); err != nil {
			fmt.Fprintln(os.Stderr, "读取 initrd 失败:", err)
			os.Exit(1)
		}
	}

	e := C.emu64_new(C.size_t(memsize))
	if e == nil {
		fmt.Fprintln(os.Stderr, "内存分配失败")
		os.Exit(1)
	}
	m := C.armemu_machine_default(e)
	defer func() { C.armemu_machine_free(m); C.emu64_free(e) }()
	if diskPath != "" {
		cdisk := C.CString(diskPath)
		rc := C.armemu_machine_blk_attach(m, cdisk)
		C.free(unsafe.Pointer(cdisk))
		if rc != 0 {
			fmt.Fprintln(os.Stderr, "virtio-blk 磁盘打开失败:", diskPath)
			os.Exit(1)
		}
	}

	cimg := C.CBytes(img)
	defer C.free(cimg)
	var cdtb uintptr
	if len(dtb) > 0 {
		cdtb = uintptr(C.CBytes(dtb))
		defer C.free(unsafe.Pointer(cdtb))
	}

	C.armemu_reset_capture()
	C.armemu_setup_capture(e)
	var entry C.uint64_t
	var cinitrd uintptr
	if len(initrd) > 0 {
		cinitrd = uintptr(C.CBytes(initrd))
		defer C.free(unsafe.Pointer(cinitrd))
	}
	if C.armemu_boot_setup_initrd(e, (*C.uint8_t)(cimg), C.size_t(len(img)),
		(*C.uint8_t)(unsafe.Pointer(cdtb)), C.size_t(len(dtb)),
		(*C.uint8_t)(unsafe.Pointer(cinitrd)), C.size_t(len(initrd)), &entry) != 0 {
		fmt.Fprintln(os.Stderr, "Image 头校验失败或内存不足")
		os.Exit(1)
	}
	fmt.Printf("boot: image=%d bytes dtb=%d bytes entry=0x%x el2\n", len(img), len(dtb), uint64(entry))
	if traceEvery > 0 {
		C.armemu_trace_every(e, C.uint(traceEvery))
	}
	rc := C.emu64_run(e, entry, C.uint64_t(maxInsns))
	res := result{
		RC:   int(rc),
		PC:   uint64(C.emu64_pc(e)),
		NZCV: uint32(C.emu64_nzcv(e)),
		Out:  C.GoString(C.armemu_get_capture()),
		Err:  int(C.emu64_last_error(e)),
	}
	out, _ := json.MarshalIndent(res, "", "  ")
	fmt.Println(string(out))
	fmt.Print(res.Out)
	if len(res.Out) > 0 && res.Out[len(res.Out)-1] != '\n' {
		fmt.Println()
	}
}

func main() {
	args := os.Args[1:]
	if len(args) >= 2 && args[0] == "boot" {
		bootCmd(args[1:])
		return
	}
	if len(args) >= 2 && args[0] == "androidboot" {
		androidBootCmd(args[1:])
		return
	}
	if len(args) < 2 || args[0] != "run" {
		usage()
	}
	path := args[1]
	base, memsize, maxInsns := uint64(0x1000), uint64(1<<20), uint64(1_000_000)
	showRegs := false
	for i := 2; i < len(args); i++ {
		switch args[i] {
		case "--base":
			i++
			base = parseU64(args[i])
		case "--mem":
			i++
			memsize = parseU64(args[i])
		case "--max":
			i++
			maxInsns = parseU64(args[i])
		case "--regs":
			showRegs = true
		default:
			usage()
		}
	}

	blob, err := os.ReadFile(path)
	if err != nil {
		fmt.Fprintln(os.Stderr, "读取失败:", err)
		os.Exit(1)
	}

	e := C.emu64_new(C.size_t(memsize))
	if e == nil {
		fmt.Fprintln(os.Stderr, "内存分配失败")
		os.Exit(1)
	}
	m := C.armemu_machine_default(e) // 挂载默认设备模型（UART/定时器/GIC）
	defer func() { C.armemu_machine_free(m); C.emu64_free(e) }()

	cblob := C.CBytes(blob)
	defer C.free(cblob)
	if rc := C.emu64_load(e, (*C.uint8_t)(cblob), C.size_t(len(blob)), C.uint64_t(base)); rc != 0 {
		fmt.Fprintln(os.Stderr, "加载越界")
		os.Exit(1)
	}

	C.armemu_reset_capture()
	C.armemu_setup_capture(e)
	rc := C.emu64_run(e, C.uint64_t(base), C.uint64_t(maxInsns))

	res := result{
		RC:   int(rc),
		PC:   uint64(C.emu64_pc(e)),
		NZCV: uint32(C.emu64_nzcv(e)),
		Out:  C.GoString(C.armemu_get_capture()),
		Err:  int(C.emu64_last_error(e)),
	}
	if showRegs {
		res.Regs = map[string]uint64{}
		for i := 0; i < 31; i++ {
			res.Regs[fmt.Sprintf("x%d", i)] = uint64(C.emu64_reg(e, C.int(i)))
		}
	}
	out, _ := json.MarshalIndent(res, "", "  ")
	fmt.Println(string(out))
	if res.Out != "" {
		fmt.Print(res.Out)
		if res.Out[len(res.Out)-1] != '\n' {
			fmt.Println()
		}
	}
}
