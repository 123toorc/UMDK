/*
 * Stage 2 No Snoop probe for RTX 4090 (NVIDIA CUDA). Standalone, no URMA.
 * hisi_ptt shows the TLP NS/RO bits; this program only generates traffic.
 *
 *   ./ns_probe <reg> <op> [count]
 *     reg   mapped   own DRAM page, cudaHostRegisterMapped
 *           default  own DRAM page, cudaHostRegisterDefault
 *           hole     IoMemory read of an unclaimed low PA (NS_PROBE_HOLE_PA,
 *                    default 0x700000000000) via /dev/mem; read only,
 *                    needs NS_PROBE_ALLOW_HOLE=1, capped at 200
 *           holew    IoMemory posted WRITE to the same hole; needs
 *                    NS_PROBE_ALLOW_HOLE_WRITE=1, capped at 64
 *           iofile   IoMemory on a PCI BAR page: NS_PROBE_IO_FILE=
 *                    /sys/bus/pci/devices/<bdf>/resource<N>, NS_PROBE_IO_OFF=
 *                    page offset, NS_PROBE_IO_REG= byte offset in the page;
 *                    needs NS_PROBE_ALLOW_IO_FILE=1, capped at 64
 *     op    write | read | both
 *     count GPU accesses (default 100000)
 *
 * IoMemory targets are single-dword; RAM targets cycle 64 dwords. All
 * targets must be below 2^47 (the upper half is UB space on this host).
 *
 * The device is chosen by GDA_EXPECT_BDF (cudaDeviceGetByPCIBusId), not by
 * CUDA ordinal. NS_PROBE_DEVCTL_NS=0|1 sets PCIe DevCtl Enable No Snoop of
 * NS_PROBE_BDF right before the target kernel, after CUDA init (the NVIDIA
 * driver sets it at context creation), and logs DevCtl at target start/end.
 *
 * NS_PROBE_TRIGGER=<file>: warm-up sink writes until the capture script
 * touches the file. After the target accesses, NS_PROBE_FLUSH (600000)
 * Mapped writes to the sink page push hisi_ptt's 4M buffers out.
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
#include <strings.h>
#include <sys/mman.h>
#include <unistd.h>

#define HOLE_PA 0x700000000000ull
#define HOLE_READ_MAX 200ul
#define IO_WRITE_MAX 64ul
#define IO_READ_MAX 200ul
#define DEFAULT_COUNT 100000ul
#define DEFAULT_FLUSH 600000ul
#define WARMUP_CHUNK 200000ul
#define WARMUP_CHUNKS 300ul
#define PA_LIMIT (1ull << 47)

#define LOG(...) do { printf(__VA_ARGS__); fflush(stdout); } while (0)

__global__ void ns_probe_kernel(unsigned int *target, unsigned int *sink,
				unsigned long n, int do_write, int do_read,
				unsigned int widx, unsigned int ridx,
				unsigned int mask, unsigned long flush)
{
	unsigned int acc = 0;

	for (unsigned long i = 0; i < n; i++) {
		if (do_write)
			((volatile unsigned int *)target)[widx + (i & mask)] =
				0x4E530000u + (unsigned int)i;
		if (do_read)
			acc += ((volatile unsigned int *)target)[ridx + (i & mask)];
		__threadfence_system();
	}
	((volatile unsigned int *)sink)[0] = acc;
	__threadfence_system();
	for (unsigned long i = 0; i < flush; i++) {
		((volatile unsigned int *)sink)[1 + (i & 63)] =
			0xF1F10000u + (unsigned int)i;
		__threadfence_system();
	}
}

static uint64_t va_to_pa(void *va, size_t pg)
{
	uint64_t ent = 0;
	int fd = open("/proc/self/pagemap", O_RDONLY);

	if (fd < 0)
		return 0;
	if (pread(fd, &ent, sizeof(ent),
		  (off_t)((uintptr_t)va / pg * 8)) != (ssize_t)sizeof(ent))
		ent = 0;
	close(fd);
	if (!(ent & (1ull << 63)))
		return 0;
	return (ent & ((1ull << 55) - 1)) * pg;
}

/* 0 = /proc/iomem has no entry covering pa; -1 = claimed or unreadable */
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

static const char *env_or(const char *name, const char *def)
{
	const char *v = getenv(name);

	return (v && *v) ? v : def;
}

static int env_is1(const char *name)
{
	return !strcmp(env_or(name, ""), "1");
}

/* ---- PCIe DevCtl via sysfs config space ---- */

static int cfg_open(const char *bdf, int flags)
{
	char path[256];

	snprintf(path, sizeof(path), "%s/%s/config",
		 env_or("NS_PROBE_PCI_SYSFS", "/sys/bus/pci/devices"), bdf);
	return open(path, flags);
}

static int pcie_cap(int fd)
{
	uint16_t status = 0;
	uint8_t pos = 0, id = 0;

	if (pread(fd, &status, 2, 0x06) != 2 || !(status & 0x10) ||
	    pread(fd, &pos, 1, 0x34) != 1)
		return -1;
	for (int guard = 0; pos >= 0x40 && guard < 48; guard++) {
		if (pread(fd, &id, 1, pos) != 1)
			return -1;
		if (id == 0x10)
			return pos;
		if (pread(fd, &pos, 1, pos + 1) != 1)
			return -1;
		pos &= ~3;
	}
	return -1;
}

static int devctl_read(const char *bdf, unsigned int *val)
{
	int fd = cfg_open(bdf, O_RDONLY), cap;
	uint16_t v = 0;

	if (fd < 0)
		return -1;
	cap = pcie_cap(fd);
	if (cap < 0 || pread(fd, &v, 2, cap + 8) != 2) {
		close(fd);
		return -1;
	}
	close(fd);
	*val = v;
	return 0;
}

static int devctl_set_ns(const char *bdf, int on)
{
	int fd = cfg_open(bdf, O_RDWR), cap;
	uint16_t v = 0;

	if (fd < 0)
		return -1;
	cap = pcie_cap(fd);
	if (cap < 0 || pread(fd, &v, 2, cap + 8) != 2) {
		close(fd);
		return -1;
	}
	v = on ? (v | 0x0800) : (v & ~0x0800);
	if (pwrite(fd, &v, 2, cap + 8) != 2) {
		close(fd);
		return -1;
	}
	close(fd);
	return 0;
}

/* ---- targets ---- */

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

static void *map_devmem(uint64_t pa, size_t pg)
{
	void *p;
	int fd = open("/dev/mem", O_RDWR | O_SYNC);

	if (fd < 0) {
		LOG("[ns] open /dev/mem errno=%d\n", errno);
		return NULL;
	}
	p = mmap(NULL, pg, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)pa);
	close(fd);
	if (p == MAP_FAILED) {
		LOG("[ns] mmap /dev/mem pa=0x%llx errno=%d (STRICT_DEVMEM?)\n",
		    (unsigned long long)pa, errno);
		return NULL;
	}
	return p;
}

/* resource<N> file -> BAR start from the sibling "resource" table */
static int resource_pa(const char *file, uint64_t *start, uint64_t *end)
{
	char tab[512], line[256];
	const char *base = strrchr(file, '/');
	unsigned long long s, e, fl;
	int idx, i = 0;
	FILE *f;

	if (!base || sscanf(base, "/resource%d", &idx) != 1 ||
	    (size_t)(base - file) + 10 > sizeof(tab))
		return -1;
	snprintf(tab, sizeof(tab), "%.*s/resource", (int)(base - file), file);
	f = fopen(tab, "r");
	if (!f)
		return -1;
	while (fgets(line, sizeof(line), f)) {
		if (i++ != idx)
			continue;
		fclose(f);
		if (sscanf(line, "%llx %llx %llx", &s, &e, &fl) != 3 || !s)
			return -1;
		*start = s;
		*end = e;
		return 0;
	}
	fclose(f);
	return -1;
}

static void *map_resource(const char *file, uint64_t off, size_t pg,
			  uint64_t *pa)
{
	uint64_t s, e;
	void *p;
	int fd;

	if (resource_pa(file, &s, &e)) {
		LOG("[ns] cannot read BAR range for %s\n", file);
		return NULL;
	}
	if (off % pg || s + off + pg - 1 > e) {
		LOG("[ns] NS_PROBE_IO_OFF=0x%llx not a page inside BAR 0x%llx-0x%llx\n",
		    (unsigned long long)off, (unsigned long long)s,
		    (unsigned long long)e);
		return NULL;
	}
	fd = open(file, O_RDWR | O_SYNC);
	if (fd < 0) {
		LOG("[ns] open %s errno=%d\n", file, errno);
		return NULL;
	}
	p = mmap(NULL, pg, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)off);
	close(fd);
	if (p == MAP_FAILED) {
		LOG("[ns] mmap %s errno=%d\n", file, errno);
		return NULL;
	}
	*pa = s + off;
	return p;
}

static int map_for_gpu(void *va, size_t len, unsigned int flags, void **gpu)
{
	cudaError_t e = cudaHostRegister(va, len, flags);

	LOG("[ns] cudaHostRegister(va=%p len=0x%zx flags=0x%x) rc=%d (%s)\n",
	    va, len, flags, (int)e, cudaGetErrorString(e));
	if (e != cudaSuccess)
		return -1;
	e = cudaHostGetDevicePointer(gpu, va, 0);
	LOG("[ns] cudaHostGetDevicePointer rc=%d (%s) gpu=%p\n", (int)e,
	    cudaGetErrorString(e), *gpu);
	return (e == cudaSuccess && *gpu) ? 0 : -1;
}

static int launch(unsigned int *target, unsigned int *sink, unsigned long n,
		  int w, int r, unsigned int widx, unsigned int ridx,
		  unsigned int mask, unsigned long flush)
{
	cudaError_t e;

	ns_probe_kernel<<<1, 1>>>(target, sink, n, w, r, widx, ridx, mask, flush);
	e = cudaGetLastError();
	if (e != cudaSuccess) {
		LOG("[ns] launch err %d (%s)\n", (int)e, cudaGetErrorString(e));
		return -1;
	}
	e = cudaDeviceSynchronize();
	if (e != cudaSuccess) {
		LOG("[ns] sync err %d (%s)\n", (int)e, cudaGetErrorString(e));
		return -1;
	}
	return 0;
}

/* Pick the CUDA device by GDA_EXPECT_BDF; returns ordinal or -1. */
static int pick_device(int verbose)
{
	const char *bdf = getenv("GDA_EXPECT_BDF");
	char actual[32] = "";
	int dev = 0;

	if (bdf && *bdf) {
		if (cudaDeviceGetByPCIBusId(&dev, bdf) != cudaSuccess) {
			fprintf(stderr, "no CUDA device at %s (CUDA_VISIBLE_DEVICES?)\n",
				bdf);
			return -1;
		}
	}
	if (cudaDeviceGetPCIBusId(actual, sizeof(actual), dev) != cudaSuccess) {
		fprintf(stderr, "cannot query PCI BDF of CUDA device %d\n", dev);
		return -1;
	}
	if (bdf && *bdf && strcasecmp(actual, bdf) &&
	    strcasecmp(actual + (strlen(actual) > strlen(bdf) ?
				 strlen(actual) - strlen(bdf) : 0), bdf)) {
		fprintf(stderr, "CUDA device %d is %s, expected %s\n", dev, actual,
			bdf);
		return -1;
	}
	if (verbose)
		LOG("[ns] cuda device %d at %s\n", dev, actual);
	return dev;
}

int main(int argc, char **argv)
{
	size_t pg = (size_t)sysconf(_SC_PAGESIZE);
	const char *reg = argc > 1 ? argv[1] : "";
	const char *op = argc > 2 ? argv[2] : "both";
	unsigned long n = argc > 3 ? strtoul(argv[3], NULL, 0) : DEFAULT_COUNT;
	int do_write = !strcmp(op, "write") || !strcmp(op, "both");
	int do_read = !strcmp(op, "read") || !strcmp(op, "both");
	unsigned long flush = strtoul(env_or("NS_PROBE_FLUSH", "600000"), NULL, 0);
	const char *ns_mode = env_or("NS_PROBE_DEVCTL_NS", "keep");
	const char *ns_bdf = env_or("NS_PROBE_BDF", env_or("GDA_EXPECT_BDF", ""));
	unsigned int flags = cudaHostRegisterMapped, widx = 0, ridx = 64,
		     mask = 63, dv0 = 0, dv1 = 0, dv2 = 0;
	uint64_t pa = 0, sink_pa = 0;
	void *host = NULL, *sink, *gpu = NULL, *sink_gpu = NULL;
	int is_io = 0, is_ram = 0, dev;

	if (argc == 2 && !strcmp(reg, "--check-bdf"))
		return pick_device(1) < 0 ? 1 : 0;

	if (!do_write && !do_read) {
		fprintf(stderr,
			"usage: %s mapped|default|hole|holew|iofile write|read|both [count]\n",
			argv[0]);
		return 2;
	}
	if (strcmp(ns_mode, "keep") && strcmp(ns_mode, "0") && strcmp(ns_mode, "1")) {
		fprintf(stderr, "NS_PROBE_DEVCTL_NS=%s, want 0|1|keep\n", ns_mode);
		return 2;
	}
	if (strcmp(ns_mode, "keep") && !*ns_bdf) {
		fprintf(stderr, "NS_PROBE_DEVCTL_NS needs NS_PROBE_BDF\n");
		return 2;
	}

	if (!strcmp(reg, "mapped") || !strcmp(reg, "default")) {
		flags = !strcmp(reg, "mapped") ? cudaHostRegisterMapped
					       : cudaHostRegisterDefault;
		is_ram = 1;
	} else if (!strcmp(reg, "hole")) {
		if (!env_is1("NS_PROBE_ALLOW_HOLE") || do_write) {
			fprintf(stderr, "hole: read only, needs NS_PROBE_ALLOW_HOLE=1\n");
			return 2;
		}
		if (n > HOLE_READ_MAX)
			n = HOLE_READ_MAX;
		is_io = 1;
	} else if (!strcmp(reg, "holew")) {
		if (!env_is1("NS_PROBE_ALLOW_HOLE_WRITE") || do_read) {
			fprintf(stderr,
				"holew: write only, needs NS_PROBE_ALLOW_HOLE_WRITE=1\n");
			return 2;
		}
		if (n > IO_WRITE_MAX)
			n = IO_WRITE_MAX;
		is_io = 1;
	} else if (!strcmp(reg, "iofile")) {
		if (!env_is1("NS_PROBE_ALLOW_IO_FILE") || !getenv("NS_PROBE_IO_FILE")) {
			fprintf(stderr,
				"iofile needs NS_PROBE_ALLOW_IO_FILE=1 NS_PROBE_IO_FILE=...\n");
			return 2;
		}
		if (n > (do_write ? IO_WRITE_MAX : IO_READ_MAX))
			n = do_write ? IO_WRITE_MAX : IO_READ_MAX;
		is_io = 1;
	} else {
		fprintf(stderr,
			"usage: %s mapped|default|hole|holew|iofile write|read|both [count]\n",
			argv[0]);
		return 2;
	}
	if (is_io) {
		flags = cudaHostRegisterIoMemory | cudaHostRegisterMapped;
		mask = 0;
	}

	dev = pick_device(1);
	if (dev < 0 || cudaSetDevice(dev) != cudaSuccess) {
		LOG("[ns] cannot select CUDA device\n");
		return 1;
	}
	(void)cudaFree(0);
	if (*ns_bdf && devctl_read(ns_bdf, &dv0) == 0)
		LOG("[ns] devctl after_cuda_init=0x%04x ns_en=%u\n", dv0,
		    (dv0 >> 11) & 1);
	LOG("[ns] page size %zu\n", pg);

	sink = alloc_dram_page(pg, &sink_pa);
	if (!sink || !sink_pa || sink_pa >= PA_LIMIT ||
	    map_for_gpu(sink, pg, cudaHostRegisterMapped, &sink_gpu))
		return 1;
	LOG("[ns] sink pa=0x%llx (Mapped; warm-up in upper half, trailing writes "
	    "in lower half)\n", (unsigned long long)sink_pa);

	if (is_ram) {
		host = alloc_dram_page(pg, &pa);
		if (!host)
			return 1;
		if (!pa) {
			LOG("[ns] refuse: no PA from pagemap (need root)\n");
			return 1;
		}
	} else if (!strcmp(reg, "iofile")) {
		unsigned long long off = strtoull(env_or("NS_PROBE_IO_OFF", "0"), NULL, 0);
		unsigned long long rb = strtoull(env_or("NS_PROBE_IO_REG", "0"), NULL, 0);

		if (rb % 4 || rb >= pg) {
			LOG("[ns] NS_PROBE_IO_REG=0x%llx must be dword aligned in page\n", rb);
			return 2;
		}
		host = map_resource(getenv("NS_PROBE_IO_FILE"), off, pg, &pa);
		if (!host)
			return 1;
		widx = ridx = (unsigned int)(rb / 4);
		LOG("[ns] iofile %s off=0x%llx reg=0x%llx\n",
		    getenv("NS_PROBE_IO_FILE"), off, rb);
	} else {
		pa = strtoull(env_or("NS_PROBE_HOLE_PA", "0x700000000000"), NULL, 0);
		if (pa % pg || iomem_unclaimed(pa)) {
			LOG("[ns] refuse: 0x%llx is not a confirmed page-aligned hole\n",
			    (unsigned long long)pa);
			return 1;
		}
		host = map_devmem(pa, pg);
		if (!host)
			return 1;
		widx = ridx = 0;
	}
	if (pa >= PA_LIMIT) {
		LOG("[ns] refuse: pa=0x%llx is >= 2^47 (UB space)\n",
		    (unsigned long long)pa);
		return 1;
	}

	LOG("[ns] reg=%s flags=0x%x op=%s count=%lu flush=%lu\n", reg, flags, op, n,
	    flush);
	LOG("[ns] target pa=0x%llx size=0x%zx\n", (unsigned long long)pa, pg);
	if (is_io)
		LOG("[ns] target dword pa=0x%llx (single address)\n",
		    (unsigned long long)(pa + widx * 4ull));
	LOG("[ns] expect writes=%lu reads=%lu flush=%lu\n", do_write ? n : 0,
	    do_read ? n : 0, flush);
	if (map_for_gpu(host, pg, flags, &gpu)) {
		LOG("[ns] REG_REFUSED: cudaHostRegister flags=0x%x on this page "
		    "(nothing sent to the target)\n", flags);
		return 3;
	}

	if (getenv("NS_PROBE_TRIGGER")) {
		const char *trig = getenv("NS_PROBE_TRIGGER");
		unsigned int *warm = (unsigned int *)((char *)sink_gpu + pg / 2);
		unsigned long c;

		LOG("[ns] warm-up: sink writes only, waiting for %s\n", trig);
		for (c = 0; c < WARMUP_CHUNKS && access(trig, F_OK) != 0; c++)
			if (launch((unsigned int *)gpu, warm, 0, 0, 0, 0, 0, 0,
				   WARMUP_CHUNK))
				return 1;
		LOG("[ns] warm-up ended after %lu chunks (%lu sink writes), trigger %s\n",
		    c, c * WARMUP_CHUNK,
		    access(trig, F_OK) == 0 ? "seen" : "NOT seen (timeout)");
		if (access(trig, F_OK) != 0)
			return 1;
	}

	if (strcmp(ns_mode, "keep")) {
		if (devctl_set_ns(ns_bdf, ns_mode[0] == '1')) {
			LOG("[ns] cannot write DevCtl of %s (root?)\n", ns_bdf);
			return 1;
		}
	}
	if (*ns_bdf && devctl_read(ns_bdf, &dv1) == 0)
		LOG("[ns] devctl target_start=0x%04x ns_en=%u (requested %s)\n", dv1,
		    (dv1 >> 11) & 1, ns_mode);
	LOG("[ns] target access start\n");
	if (launch((unsigned int *)gpu, (unsigned int *)sink_gpu, n, do_write,
		   do_read, widx, ridx, mask, flush))
		return 1;
	if (*ns_bdf && devctl_read(ns_bdf, &dv2) == 0)
		LOG("[ns] devctl target_end=0x%04x ns_en=%u\n", dv2, (dv2 >> 11) & 1);
	LOG("[ns] done: sink=0x%08x\n", ((volatile unsigned int *)sink)[0]);
	if (is_ram && do_write && n)
		LOG("[ns] cpu sees target[%lu]=0x%08x (expect 0x%08x)\n",
		    (n - 1) & 63, ((volatile unsigned int *)host)[(n - 1) & 63],
		    0x4E530000u + (unsigned int)(n - 1));

	(void)cudaHostUnregister(host);
	(void)cudaHostUnregister(sink);
	return 0;
}
