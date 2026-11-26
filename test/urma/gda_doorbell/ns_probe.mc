/*
 * No Snoop 探测：GPU 只碰安全的低地址，配合 hisi_ptt 看 TLP 的 NS/RO 位。
 *
 *   ./ns_probe <reg> <op> [count]
 *     reg   mapped  自有 DRAM 页，mcHostRegister(Mapped)
 *           default 自有 DRAM 页，mcHostRegister(Default)
 *           io      自有 DRAM 页，mcHostRegister(IoMemory)。MACA 对 RAM 页返回 2
 *                   （实测），留着只为确认这一点
 *           hole    0x700000000000 空洞（/dev/mem + IoMemory，和门铃同一个 flag），
 *                   只许读，还要 NS_PROBE_ALLOW_HOLE=1。之前这个地址读过 200 次都活着
 *     op    write | read | both
 *     count GPU 访问次数，默认 100000；hole 固定上限 200
 *
 * 不用 URMA，不碰 UB，不碰 bit 47 以上的任何地址。目标 PA 会打印成
 * "[ns] target pa=0x... size=0x..."，抓包脚本按它从 trace 里挑出目标的 TLP。
 * 读出来的累加值写到另一页 Mapped 的 sink 页里。
 *
 * 目标访问之后再往 sink 页写 NS_PROBE_FLUSH 次（默认 600000，约 19M 的 TLP）。
 * hisi_ptt 要攒满 4M 硬件缓冲才交给 AUX，perf 停的时候没满的那块会丢，
 * 10 万次访问只有 3.2M，不跟 filler 就整块丢掉。sink 写的条数也是抓包是否
 * 完整的对照。
 *
 * NS_PROBE_TRIGGER=<file>：和 ptt_doorbell_capture.sh 一样先预热，只写 sink 页，
 * 直到这个文件出现（抓包脚本确认 perf.data 真的在长）才碰目标。
 */
#include <mcr/mc_runtime.h>
#include "maca_bdf.h"
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#define REG_MAPPED 0x2
#define REG_IO_MEMORY 0x4

#define HOLE_PA 0x700000000000ull
#define HOLE_MAX_COUNT 200ul
#define DEFAULT_COUNT 100000ul
#define DEFAULT_FLUSH 600000ul
#define WARMUP_CHUNK 200000ul
#define WARMUP_CHUNKS 300ul

#define LOG(...) do { printf(__VA_ARGS__); fflush(stdout); } while (0)

__global__ void ns_probe_kernel(unsigned int *target, unsigned int *sink,
				unsigned long n, int do_write, int do_read, unsigned long flush)
{
	unsigned int acc = 0;

	for (unsigned long i = 0; i < n; i++) {
		if (do_write)
			((volatile unsigned int *)target)[i & 63] = 0x4E530000u + (unsigned int)i;
		if (do_read)
			acc += ((volatile unsigned int *)target)[64 + (i & 63)];
		__threadfence_system();
	}
	((volatile unsigned int *)sink)[0] = acc;
	__threadfence_system();
	for (unsigned long i = 0; i < flush; i++) {
		((volatile unsigned int *)sink)[1 + (i & 63)] = 0xF1F10000u + (unsigned int)i;
		__threadfence_system();
	}
}

static uint64_t va_to_pa(void *va, size_t pg)
{
	uint64_t ent = 0;
	int fd = open("/proc/self/pagemap", O_RDONLY);

	if (fd < 0)
		return 0;
	if (pread(fd, &ent, sizeof(ent), (off_t)((uintptr_t)va / pg * 8)) != (ssize_t)sizeof(ent))
		ent = 0;
	close(fd);
	if (!(ent & (1ull << 63)))
		return 0;
	return (ent & ((1ull << 55) - 1)) * pg;
}

/* 0 表示 /proc/iomem 里没有任何条目覆盖 pa，-1 表示有或者读不到 */
static int iomem_unclaimed(uint64_t pa)
{
	FILE *f = fopen("/proc/iomem", "r");
	char line[512];
	unsigned long long s, e;
	int nonzero = 0, hit = 0;

	if (!f)
		return -1;
	while (fgets(line, sizeof(line), f)) {
		if (sscanf(line, " %llx-%llx", &s, &e) != 2)
			continue;
		if (e)
			nonzero = 1;
		if (s <= pa && pa <= e) {
			LOG("[ns] /proc/iomem claims it: %s", line);
			hit = 1;
		}
	}
	fclose(f);
	if (!nonzero) {
		LOG("[ns] /proc/iomem shows only zeros (not root?)\n");
		return -1;
	}
	return hit ? -1 : 0;
}

static void *alloc_dram_page(size_t pg, uint64_t *pa)
{
	void *p = aligned_alloc(pg, pg);

	if (!p)
		return NULL;
	memset(p, 0, pg);
	if (mlock(p, pg) != 0)
		LOG("[ns] mlock errno=%d\n", errno);
	*pa = va_to_pa(p, pg);
	return p;
}

static int map_for_gpu(void *va, size_t len, unsigned int flags, void **gpu)
{
	mcError_t e = mcHostRegister(va, len, flags);

	LOG("[ns] mcHostRegister(va=%p len=0x%zx flags=0x%x) rc=%d\n", va, len, flags, (int)e);
	if (e != mcSuccess)
		return -1;
	e = mcHostGetDevicePointer(gpu, va, 0);
	LOG("[ns] mcHostGetDevicePointer rc=%d gpu=%p\n", (int)e, *gpu);
	return (e == mcSuccess && *gpu) ? 0 : -1;
}

static int launch(unsigned int *target, unsigned int *sink, unsigned long n, int w, int r,
		  unsigned long flush)
{
	mcError_t e;

	ns_probe_kernel<<<1, 1>>>(target, sink, n, w, r, flush);
	e = mcGetLastError();
	if (e != mcSuccess) {
		LOG("[ns] launch err %d\n", (int)e);
		return -1;
	}
	e = mcDeviceSynchronize();
	if (e != mcSuccess) {
		LOG("[ns] sync err %d\n", (int)e);
		return -1;
	}
	return 0;
}

int main(int argc, char **argv)
{
	size_t pg = (size_t)sysconf(_SC_PAGESIZE);
	const char *reg = argc > 1 ? argv[1] : "";
	const char *op = argc > 2 ? argv[2] : "both";
	unsigned long n = argc > 3 ? strtoul(argv[3], NULL, 0) : DEFAULT_COUNT;
	int do_write = !strcmp(op, "write") || !strcmp(op, "both");
	int do_read = !strcmp(op, "read") || !strcmp(op, "both");
	unsigned int flags;
	uint64_t pa = 0, sink_pa = 0;
	void *host, *sink, *gpu = NULL, *sink_gpu = NULL;
	int is_hole = 0;
	const char *fenv = getenv("NS_PROBE_FLUSH");
	unsigned long flush = fenv ? strtoul(fenv, NULL, 0) : DEFAULT_FLUSH;

	if (check_gpu_bdf() != 0)
		return 1;
	if (argc == 2 && !strcmp(reg, "--check-bdf"))
		return getenv("GDA_EXPECT_BDF") ? 0 : 2;

	if (!do_write && !do_read) {
		fprintf(stderr, "usage: %s mapped|io|hole write|read|both [count]\n", argv[0]);
		return 2;
	}
	if (!strcmp(reg, "mapped")) {
		flags = REG_MAPPED;
	} else if (!strcmp(reg, "default")) {
		flags = 0x0;
	} else if (!strcmp(reg, "io")) {
		flags = REG_IO_MEMORY;
	} else if (!strcmp(reg, "hole")) {
		const char *allow = getenv("NS_PROBE_ALLOW_HOLE");

		if (!allow || strcmp(allow, "1")) {
			fprintf(stderr, "hole needs NS_PROBE_ALLOW_HOLE=1\n");
			return 2;
		}
		if (do_write) {
			fprintf(stderr, "hole is read-only in this probe\n");
			return 2;
		}
		flags = REG_IO_MEMORY;
		is_hole = 1;
		if (n > HOLE_MAX_COUNT)
			n = HOLE_MAX_COUNT;
	} else {
		fprintf(stderr, "usage: %s mapped|default|io|hole write|read|both [count]\n", argv[0]);
		return 2;
	}

	if (mcSetDevice(0) != mcSuccess) {
		LOG("[ns] mcSetDevice failed\n");
		return 1;
	}

	sink = alloc_dram_page(pg, &sink_pa);
	if (!sink || !sink_pa || (sink_pa >> 47) || map_for_gpu(sink, pg, REG_MAPPED, &sink_gpu))
		return 1;
	LOG("[ns] sink pa=0x%llx (Mapped; warm-up in upper half, trailing writes in lower half)\n", (unsigned long long)sink_pa);

	if (is_hole) {
		int fd;

		if (iomem_unclaimed(HOLE_PA)) {
			LOG("[ns] refuse: 0x%llx is not confirmed as a hole\n", (unsigned long long)HOLE_PA);
			return 1;
		}
		fd = open("/dev/mem", O_RDWR | O_SYNC);
		if (fd < 0) {
			LOG("[ns] open /dev/mem errno=%d\n", errno);
			return 1;
		}
		host = mmap(NULL, pg, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)HOLE_PA);
		close(fd);
		if (host == MAP_FAILED) {
			LOG("[ns] mmap /dev/mem errno=%d\n", errno);
			return 1;
		}
		pa = HOLE_PA;
	} else {
		host = alloc_dram_page(pg, &pa);
		if (!host)
			return 1;
		if (!pa) {
			LOG("[ns] refuse: no PA from pagemap (need root)\n");
			return 1;
		}
	}
	if (pa >> 47) {
		LOG("[ns] refuse: pa=0x%llx has bit 47 set\n", (unsigned long long)pa);
		return 1;
	}

	LOG("[ns] reg=%s flags=0x%x op=%s count=%lu flush=%lu\n", reg, flags, op, n, flush);
	LOG("[ns] target pa=0x%llx size=0x%zx\n", (unsigned long long)pa, pg);
	if (map_for_gpu(host, pg, flags, &gpu)) {
		LOG("[ns] REG_REFUSED: mcHostRegister flags=0x%x on this page\n", flags);
		return 3;
	}

	if (getenv("NS_PROBE_TRIGGER")) {
		const char *trig = getenv("NS_PROBE_TRIGGER");
		unsigned long c;
		unsigned int *warm = (unsigned int *)((char *)sink_gpu + pg / 2);

		LOG("[ns] warm-up: sink writes only, waiting for %s\n", trig);
		for (c = 0; c < WARMUP_CHUNKS && access(trig, F_OK) != 0; c++)
			if (launch((unsigned int *)gpu, warm, 0, 0, 0, WARMUP_CHUNK))
				return 1;
		LOG("[ns] warm-up ended after %lu chunks, trigger %s\n", c,
		    access(trig, F_OK) == 0 ? "seen" : "NOT seen (timeout)");
		if (access(trig, F_OK) != 0)
			return 1;
	}

	LOG("[ns] target access start\n");
	if (launch((unsigned int *)gpu, (unsigned int *)sink_gpu, n, do_write, do_read, flush))
		return 1;
	LOG("[ns] done: sink=0x%08x\n", ((volatile unsigned int *)sink)[0]);
	if (!is_hole && do_write && n)
		LOG("[ns] cpu sees target[%lu]=0x%08x (expect 0x%08x)\n", (n - 1) & 63,
		    ((volatile unsigned int *)host)[(n - 1) & 63], 0x4E530000u + (unsigned int)(n - 1));

	(void)mcHostUnregister(host);
	(void)mcHostUnregister(sink);
	return 0;
}
