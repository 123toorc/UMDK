/*
 * gda_doorbell 洪泛测试的 CUDA 版本，给 A100 这类卡用，不依赖 URMA。
 *
 * 目标不再是 UDMA 门铃，而总是一个指定的物理页：
 *   GDA_TARGET_PA=<pa>            经 /dev/mem 映射（适合空洞）
 *   GDA_TARGET_FILE=<path>        经 sysfs 的 resourceN 映射（适合被驱动占用的 BAR，
 *   GDA_TARGET_OFF=<off>          IO_STRICT_DEVMEM 下 /dev/mem 不让映射这种区域）
 * 映射后用 cudaHostRegister(IoMemory) 交给 GPU，CPU 从不访问它。
 *
 * GDA_DB_MODE=none|write|read 决定 GPU 对目标做什么，默认 none（只写 filler 页）。
 * 其余和 gda_doorbell 的 use_gpu=2 一致：预热期只写 filler 页，等触发文件出现
 * 再访问目标；每访问一次目标夹 inner 次 filler 写，把 PTT 缓冲推上盘。
 *
 * A100 的系统物理地址是 47 位。对 2^47 以上的目标，预期是 cudaHostRegister
 * 直接失败（DMA 映射超出掩码），程序会打印 TARGET REFUSED 并正常退出。
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <cuda_runtime.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#define FLOOD_OUTER 200ul
#define FLOOD_INNER 10000ul
#define WARMUP_CHUNK 200000ul
#define WARMUP_CHUNKS 300ul
#define DEFAULT_TRIGGER "/var/tmp/gda_flood_go"
#define STREAM_BASE 0xD4A40000u

__global__ void stream_dram_kernel(unsigned int *ptr, unsigned int base, unsigned long iters)
{
	for (unsigned long i = 0; i < iters; i++) {
		((volatile unsigned int *)ptr)[0] = base + (unsigned int)i;
		__threadfence_system();
	}
}

/* mode：0 不碰目标，1 写，2 读（读回的值写进 dram[1]，免得被优化掉） */
__global__ void flood_kernel(unsigned int *tgt, unsigned int *dram,
			     unsigned long outer, unsigned long inner, int mode)
{
	for (unsigned long i = 0; i < outer; i++) {
		if (mode == 1)
			((volatile unsigned int *)tgt)[0] = 0x5AA50000u + (unsigned int)i;
		else if (mode == 2)
			((volatile unsigned int *)dram)[1] = ((volatile unsigned int *)tgt)[0];
		__threadfence_system();
		for (unsigned long j = 0; j < inner; j++) {
			((volatile unsigned int *)dram)[0] = 0xD4A40000u + (unsigned int)j;
			__threadfence_system();
		}
	}
}

static void print_pagemap_pa(void *va, size_t pg)
{
	uint64_t ent = 0;
	uint64_t vpn = (uint64_t)(uintptr_t)va / pg;
	int fd = open("/proc/self/pagemap", O_RDONLY);

	if (fd < 0 || pread(fd, &ent, sizeof(ent), (off_t)(vpn * 8)) != (ssize_t)sizeof(ent)) {
		printf("[dram] pagemap read failed errno=%d\n", errno);
		if (fd >= 0)
			close(fd);
		return;
	}
	close(fd);
	printf("[dram] pagemap entry=0x%lx PA=0x%lx\n", (unsigned long)ent,
	       (unsigned long)((ent & ((1ULL << 55) - 1)) * pg));
}

static unsigned long env_ul(const char *name, unsigned long def)
{
	const char *v = getenv(name);

	return (v && *v) ? strtoul(v, NULL, 0) : def;
}

static int cuda_ok(cudaError_t e, const char *what)
{
	printf("[cuda] %s: %s (%d)\n", what, cudaGetErrorString(e), (int)e);
	return e == cudaSuccess;
}

/* 映射目标页，返回页基址 VA，*off 是页内偏移 */
static void *map_target(size_t pg, uintptr_t *off)
{
	const char *pa_s = getenv("GDA_TARGET_PA");
	const char *file = getenv("GDA_TARGET_FILE");
	uint64_t want, base;
	void *va;
	int fd;

	if (file && *file) {
		want = env_ul("GDA_TARGET_OFF", 0);
		fd = open(file, O_RDWR | O_SYNC);
	} else if (pa_s && *pa_s) {
		file = "/dev/mem";
		want = strtoull(pa_s, NULL, 0);
		fd = open(file, O_RDWR | O_SYNC);
	} else {
		printf("[flood] abort: set GDA_TARGET_PA or GDA_TARGET_FILE\n");
		return NULL;
	}
	if (fd < 0) {
		printf("[flood] abort: open %s: %s\n", file, strerror(errno));
		return NULL;
	}
	base = want & ~(uint64_t)(pg - 1);
	va = mmap(NULL, pg, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)base);
	close(fd);
	if (va == MAP_FAILED) {
		printf("[flood] abort: mmap %s @0x%lx: %s\n", file, (unsigned long)base,
		       strerror(errno));
		return NULL;
	}
	*off = (uintptr_t)(want & (pg - 1) & ~(uint64_t)3);
	printf("[flood] target %s + 0x%lx, host va=%p\n", file, (unsigned long)want, va);
	if (!strcmp(file, "/dev/mem"))
		printf("[flood] target PA = 0x%lx\n", (unsigned long)want);
	return va;
}

int main(void)
{
	static const char *const mode_name[] = { "none", "write", "read" };
	size_t pg = (size_t)sysconf(_SC_PAGESIZE);
	unsigned long outer = env_ul("GDA_FLOOD_OUTER", FLOOD_OUTER);
	unsigned long inner = env_ul("GDA_FLOOD_INNER", FLOOD_INNER);
	int cdev = (int)env_ul("GDA_CUDA_DEV", 0);
	const char *trigger = getenv("GDA_FLOOD_TRIGGER");
	const char *m = getenv("GDA_DB_MODE");
	void *dram_gpu = NULL, *tgt_gpu = NULL, *tgt;
	struct timespec t0, t1;
	unsigned long chunk;
	unsigned int *dram;
	uintptr_t off = 0;
	char bus[32] = "";
	cudaError_t e;
	int mode;

	if (!trigger || !*trigger)
		trigger = DEFAULT_TRIGGER;
	if (!m || !*m || !strcmp(m, "none"))
		mode = 0;
	else if (!strcmp(m, "write"))
		mode = 1;
	else if (!strcmp(m, "read"))
		mode = 2;
	else {
		printf("[flood] abort: GDA_DB_MODE=%s, want none|write|read\n", m);
		return 1;
	}

	printf("========== CUDA FLOOD: GDA_DB_MODE=%s (%s) ==========\n", mode_name[mode],
	       mode ? "REALLY touches the target" : "rehearsal, target is never touched");
	if (!cuda_ok(cudaSetDevice(cdev), "cudaSetDevice"))
		return 1;
	cudaDeviceGetPCIBusId(bus, sizeof(bus), cdev);
	printf("[cuda] device %d at %s, page size %zu\n", cdev, bus, pg);

	dram = (unsigned int *)aligned_alloc(pg, pg);
	if (!dram)
		return 1;
	memset(dram, 0, pg);
	(void)mlock(dram, pg);
	printf("[flood] filler page va=%p\n", (void *)dram);
	print_pagemap_pa(dram, pg);
	if (!cuda_ok(cudaHostRegister(dram, pg, cudaHostRegisterMapped), "filler register") ||
	    !cuda_ok(cudaHostGetDevicePointer(&dram_gpu, dram, 0), "filler device ptr"))
		return 1;

	tgt = map_target(pg, &off);
	if (!tgt)
		return 1;
	e = cudaHostRegister(tgt, pg, cudaHostRegisterIoMemory | cudaHostRegisterMapped);
	printf("[flood] target cudaHostRegister(IoMemory) rc=%d\n", (int)e);
	if (!cuda_ok(e, "target register")) {
		printf("[flood] ==== TARGET REFUSED by CUDA, nothing was sent ====\n");
		return 2;
	}
	if (!cuda_ok(cudaHostGetDevicePointer(&tgt_gpu, tgt, 0), "target device ptr"))
		return 1;
	printf("[flood] target gpu va = 0x%lx\n", (unsigned long)((uintptr_t)tgt_gpu + off));
	printf("[flood] outer=%lu inner=%lu\n", outer, inner);

	printf("[flood] warm-up: filler writes only, waiting for %s\n", trigger);
	fflush(stdout);
	for (chunk = 0; chunk < WARMUP_CHUNKS; chunk++) {
		if (access(trigger, F_OK) == 0)
			break;
		stream_dram_kernel<<<1, 1>>>((unsigned int *)dram_gpu, STREAM_BASE, WARMUP_CHUNK);
		if (cudaDeviceSynchronize() != cudaSuccess)
			break;
	}
	printf("[flood] warm-up ended after %lu chunks, trigger %s\n", chunk,
	       access(trigger, F_OK) == 0 ? "seen" : "NOT seen (timeout)");

	printf("[flood] ==== GPU ABOUT TO %s THE TARGET ====\n",
	       mode == 1 ? "WRITE" : mode == 2 ? "READ" : "SKIP");
	fflush(stdout);
	sync();

	((volatile unsigned int *)dram)[1] = 0xDEADBEEFu;
	clock_gettime(CLOCK_MONOTONIC, &t0);
	flood_kernel<<<1, 1>>>((unsigned int *)((uintptr_t)tgt_gpu + off),
			       (unsigned int *)dram_gpu, outer, inner, mode);
	cuda_ok(cudaGetLastError(), "flood launch");
	fflush(stdout);
	e = cudaDeviceSynchronize();
	clock_gettime(CLOCK_MONOTONIC, &t1);
	cuda_ok(e, "flood sync");

	printf("[flood] kernel took %.3f ms for %lu target accesses\n",
	       (t1.tv_sec - t0.tv_sec) * 1e3 + (t1.tv_nsec - t0.tv_nsec) / 1e6,
	       mode ? outer : 0ul);
	printf("[flood] read-back dram[1] = 0x%08x%s\n", ((volatile unsigned int *)dram)[1],
	       ((volatile unsigned int *)dram)[1] == 0xDEADBEEFu ? " (sentinel, untouched)" : "");
	printf("[flood] ==== SURVIVED ====\n");
	fflush(stdout);
	sync();

	/* 不清理直接退出：GPU 出过错的话正常 teardown 可能卡住，perf 就停不下来 */
	_exit(0);
}
