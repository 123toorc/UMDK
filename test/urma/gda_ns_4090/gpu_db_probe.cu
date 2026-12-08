/*
 * Stage 3: RTX 4090 rings the UDMA doorbell under hisi_ptt.
 *
 * CUDA side only — URMA lives in gpu_db_urma.c (gcc) so nvcc never parses
 * udma_u_common.h / arm_neon.h.
 *
 * WARNING: without host PAB 0x01DC4403, a GPU doorbell write can hang the box.
 * Capture script requires GDA_GPU_DB=1.
 *
 * Doorbell registration (GDA_DB_REG, default auto = udma,devmem,mapped):
 *   udma    cudaHostRegister(IoMemory) on the liburma doorbell mmap
 *   devmem  mmap the doorbell PA via /dev/mem, then IoMemory on that page
 *   mapped  cudaHostRegister(Mapped) on the liburma mmap (needs RmSysmemNoSnoop
 *           0x2 for SYS_NONCOH; RM normally refuses cached flags on MMIO)
 * Registration never touches the doorbell. GDA_DB_PA overrides the PA (page or
 * register address) when /proc/self/pagemap cannot resolve it.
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

#include "gpu_db_urma.h"

#define FLOOD_OUTER 200ul
#define FLOOD_INNER 10000ul
#define WARMUP_CHUNK 200000ul
#define WARMUP_CHUNKS 300ul
#define DEFAULT_FLUSH 600000ul

#define LOG(...) do { printf(__VA_ARGS__); fflush(stdout); } while (0)

__global__ void stream_sink(unsigned int *ptr, unsigned int base, unsigned long n)
{
	for (unsigned long i = 0; i < n; i++) {
		((volatile unsigned int *)ptr)[1 + (i & 63)] = base + (unsigned int)i;
		__threadfence_system();
	}
}

__global__ void flood_db(unsigned int *db, unsigned int *sink, unsigned long outer,
			 unsigned long inner, int mode, unsigned long flush)
{
	for (unsigned long i = 0; i < outer; i++) {
		if (mode == 1)
			((volatile unsigned int *)db)[0] = 0xDB409000u + (unsigned int)i;
		else if (mode == 2)
			((volatile unsigned int *)sink)[0] = ((volatile unsigned int *)db)[0];
		__threadfence_system();
		for (unsigned long j = 0; j < inner; j++) {
			((volatile unsigned int *)sink)[1 + (j & 63)] =
				0xD4A40000u + (unsigned int)j;
			__threadfence_system();
		}
	}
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

static void log_vma_flags(void *va)
{
	char line[512], perm[8];
	unsigned long lo, hi;
	int hit = 0;
	FILE *f = fopen("/proc/self/smaps", "r");

	if (!f)
		return;
	while (fgets(line, sizeof(line), f)) {
		if (sscanf(line, "%lx-%lx %7s", &lo, &hi, perm) == 3) {
			hit = (uintptr_t)va >= lo && (uintptr_t)va < hi;
			if (hit)
				LOG("[db] vma %s", line);
		} else if (hit && !strncmp(line, "VmFlags:", 8)) {
			LOG("[db] vma %s", line);
			LOG("[db] vma io=%d pfnmap=%d\n", strstr(line, " io") != NULL,
			    strstr(line, " pf") != NULL);
			break;
		}
	}
	fclose(f);
}

static int pa_bits(uint64_t pa)
{
	int b = 0;

	while (pa) {
		b++;
		pa >>= 1;
	}
	return b;
}

static void *map_devmem(uint64_t pa_page, size_t pg)
{
	void *p;
	int fd = open("/dev/mem", O_RDWR | O_SYNC);

	if (fd < 0) {
		LOG("[db] devmem: open /dev/mem errno=%d (%s)\n", errno, strerror(errno));
		return NULL;
	}
	p = mmap(NULL, pg, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)pa_page);
	close(fd);
	if (p == MAP_FAILED) {
		LOG("[db] devmem: mmap pa=0x%llx errno=%d (%s)%s\n",
		    (unsigned long long)pa_page, errno, strerror(errno),
		    errno == EPERM ? " -- STRICT_DEVMEM/IO_STRICT_DEVMEM; boot with iomem=relaxed" : "");
		return NULL;
	}
	return p;
}

/* Returns 0 and sets *gpu on success; never dereferences va. */
static int try_register(const char *how, void *va, size_t pg, unsigned int flags,
			void **gpu)
{
	cudaError_t e = cudaHostRegister(va, pg, flags);

	LOG("[db] reg %-6s va=%p flags=0x%x rc=%d (%s)\n", how, va, flags, (int)e,
	    cudaGetErrorString(e));
	if (e != cudaSuccess) {
		(void)cudaGetLastError();
		return -1;
	}
	if (cudaHostGetDevicePointer(gpu, va, 0) != cudaSuccess) {
		LOG("[db] reg %-6s get device pointer failed\n", how);
		(void)cudaGetLastError();
		(void)cudaHostUnregister(va);
		return -1;
	}
	return 0;
}

/* CUDA ordinal of GDA_EXPECT_BDF (device 0 when unset), or -1. */
static int pick_device(void)
{
	const char *bdf = getenv("GDA_EXPECT_BDF");
	int dev = 0;

	if (bdf && *bdf && cudaDeviceGetByPCIBusId(&dev, bdf) != cudaSuccess) {
		fprintf(stderr, "no CUDA device at %s\n", bdf);
		return -1;
	}
	return dev;
}

static unsigned long env_ul(const char *name, unsigned long def)
{
	const char *v = getenv(name);

	return (v && *v) ? strtoul(v, NULL, 0) : def;
}

int main(int argc, char **argv)
{
	struct gpu_db_urma *urma;
	size_t pg = (size_t)sysconf(_SC_PAGESIZE);
	const char *dev = argc > 1 ? argv[1] : NULL;
	uint32_t eid = argc > 2 ? (uint32_t)atoi(argv[2]) : 0;
	const char *mode_s = getenv("GDA_DB_MODE");
	const char *trigger = getenv("NS_PROBE_TRIGGER");
	unsigned long outer = env_ul("GDA_FLOOD_OUTER", FLOOD_OUTER);
	unsigned long inner = env_ul("GDA_FLOOD_INNER", FLOOD_INNER);
	unsigned long flush = env_ul("NS_PROBE_FLUSH", DEFAULT_FLUSH);
	void *db_page = NULL, *db_gpu = NULL, *sink = NULL, *sink_gpu = NULL;
	uintptr_t db_off = 0;
	uint64_t sink_pa = 0, db_pa = 0;
	unsigned long dma_bits = env_ul("GDA_DMA_MASK_BITS", 0);
	const char *reg_how, *reg_used = NULL;
	char bus[32] = "";
	cudaError_t e;
	int mode = 0;
	unsigned long chunk;

	int cuda_dev;

	if (argc == 2 && !strcmp(argv[1], "--check-bdf"))
		return pick_device() < 0 ? 1 : 0;
	if (!dev) {
		fprintf(stderr, "usage: %s <urma_dev> [eid]\n", argv[0]);
		return 2;
	}

	if (!mode_s || !*mode_s || !strcmp(mode_s, "none"))
		mode = 0;
	else if (!strcmp(mode_s, "write"))
		mode = 1;
	else if (!strcmp(mode_s, "read"))
		mode = 2;
	else {
		fprintf(stderr, "GDA_DB_MODE=%s, want none|write|read\n", mode_s);
		return 2;
	}
	if (!trigger || !*trigger)
		trigger = "/var/tmp/gda_4090_db_go";

	LOG("=== stage3: GPU doorbell probe (GDA_DB_MODE=%s) ===\n",
	    mode ? (mode == 1 ? "write" : "read") : "none");
	LOG("WARNING: write/read can hang the box without PAB 0x01DC4403 (host inbound NoSnp).\n");

	cuda_dev = pick_device();
	if (cuda_dev < 0 || cudaSetDevice(cuda_dev) != cudaSuccess) {
		LOG("[cuda] cannot select CUDA device\n");
		return 1;
	}
	cudaDeviceGetPCIBusId(bus, sizeof(bus), cuda_dev);
	LOG("[cuda] device %d at %s\n", cuda_dev, bus);

	urma = gpu_db_urma_open(dev, eid);
	if (!urma) {
		LOG("[urma] setup failed (set DEV / install liburma)\n");
		return 1;
	}
	if (gpu_db_urma_doorbell(urma, pg, &db_page, &db_off)) {
		LOG("[db] cannot resolve doorbell page\n");
		return 1;
	}
	LOG("[db] mmap page=%p reg_off=0x%lx\n", db_page, (unsigned long)db_off);
	log_vma_flags(db_page);
	db_pa = env_ul("GDA_DB_PA", 0);
	if (db_pa)
		db_pa &= ~(uint64_t)(pg - 1);
	else
		db_pa = va_to_pa(db_page, pg);
	if (db_pa) {
		LOG("[db] pa page=0x%llx reg=0x%llx bits=%d (%s)\n",
		    (unsigned long long)db_pa, (unsigned long long)(db_pa + db_off),
		    pa_bits(db_pa + db_off), getenv("GDA_DB_PA") ? "GDA_DB_PA" : "pagemap");
		if (dma_bits && pa_bits(db_pa + db_off) > (int)dma_bits)
			LOG("[db] WARN pa above GPU dma_mask_bits=%lu: without an IOMMU "
			    "dma_map_resource fails (dmesg: Failed to DMA map MMIO range)\n",
			    dma_bits);
	} else {
		LOG("[db] pa unknown (pagemap gave 0; run as root or set GDA_DB_PA)\n");
	}

	sink = aligned_alloc(pg, pg);
	if (!sink)
		return 1;
	memset(sink, 0, pg);
	(void)mlock(sink, pg);
	sink_pa = va_to_pa(sink, pg);
	if (!sink_pa || (sink_pa >> 47)) {
		LOG("[sink] refuse bad PA 0x%llx\n", (unsigned long long)sink_pa);
		return 1;
	}
	e = cudaHostRegister(sink, pg, cudaHostRegisterMapped);
	if (e != cudaSuccess ||
	    cudaHostGetDevicePointer(&sink_gpu, sink, 0) != cudaSuccess) {
		LOG("[sink] Mapped register failed\n");
		return 1;
	}
	LOG("[ns] sink pa=0x%llx\n", (unsigned long long)sink_pa);

	reg_how = getenv("GDA_DB_REG");
	if (!reg_how || !*reg_how)
		reg_how = "auto";
	if (!db_gpu && (!strcmp(reg_how, "auto") || !strcmp(reg_how, "udma")) &&
	    !try_register("udma", db_page, pg,
			  cudaHostRegisterIoMemory | cudaHostRegisterMapped, &db_gpu))
		reg_used = "udma";
	if (!db_gpu && (!strcmp(reg_how, "auto") || !strcmp(reg_how, "devmem"))) {
		void *alt = NULL;

		if (db_pa)
			alt = map_devmem(db_pa, pg);
		else
			LOG("[db] reg devmem skipped: doorbell PA unknown (set GDA_DB_PA)\n");

		if (alt && !try_register("devmem", alt, pg,
					 cudaHostRegisterIoMemory | cudaHostRegisterMapped,
					 &db_gpu)) {
			reg_used = "devmem";
			log_vma_flags(alt);
		} else if (alt) {
			munmap(alt, pg);
		}
	}
	if (!db_gpu && (!strcmp(reg_how, "auto") || !strcmp(reg_how, "mapped")) &&
	    !try_register("mapped", db_page, pg, cudaHostRegisterMapped, &db_gpu))
		reg_used = "mapped";
	if (reg_used && !strcmp(reg_used, "mapped"))
		LOG("[db] WARN mapped: SYS_NONCOH only with RmSysmemNoSnoop 0x2; check "
		    "dmesg 'RmSysmemNoSnoop' before any write\n");
	if (!db_gpu) {
		LOG("[db] REG_REFUSED: no registration path worked (GDA_DB_REG=%s); "
		    "see dmesg NVRM lines\n", reg_how);
		LOG("[db] ==== nothing was sent to the doorbell ====\n");
		return 3;
	}
	LOG("[db] REGISTERED via %s\n", reg_used);
	LOG("[db] gpu va=0x%lx (page+0x%lx)\n",
	    (unsigned long)((uintptr_t)db_gpu + db_off), (unsigned long)db_off);
	LOG("[ns] target pa=doorbell (page+0x%lx) size=0x%zx\n",
	    (unsigned long)db_off, pg);

	LOG("[db] warm-up: sink writes only, waiting for %s\n", trigger);
	for (chunk = 0; chunk < WARMUP_CHUNKS && access(trigger, F_OK) != 0; chunk++) {
		stream_sink<<<1, 1>>>((unsigned int *)((char *)sink_gpu + pg / 2),
				     0xA11C0000u, WARMUP_CHUNK);
		if (cudaDeviceSynchronize() != cudaSuccess)
			break;
	}
	LOG("[db] warm-up ended after %lu chunks, trigger %s\n", chunk,
	    access(trigger, F_OK) == 0 ? "seen" : "NOT seen (timeout)");
	if (access(trigger, F_OK) != 0)
		return 1;

	LOG("[db] ==== GPU ABOUT TO %s THE DOORBELL ====\n",
	    mode == 1 ? "WRITE" : mode == 2 ? "READ" : "SKIP");
	flood_db<<<1, 1>>>((unsigned int *)((uintptr_t)db_gpu + db_off),
			   (unsigned int *)sink_gpu, outer, inner, mode, flush);
	e = cudaGetLastError();
	LOG("[db] launch rc=%d (%s)\n", (int)e, cudaGetErrorString(e));
	e = cudaDeviceSynchronize();
	LOG("[db] sync rc=%d (%s)\n", (int)e, cudaGetErrorString(e));
	LOG("[ns] done: sink=0x%08x\n", ((volatile unsigned int *)sink)[0]);
	if (mode == 0)
		LOG("[db] ==== SURVIVED (rehearsal, doorbell never touched) ====\n");
	else
		LOG("[db] ==== SURVIVED (unexpected if PAB not set) ====\n");

	/* Avoid teardown if the GPU faulted — let the process exit hard. */
	(void)urma;
	_exit(0);
}
