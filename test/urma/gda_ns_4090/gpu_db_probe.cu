/*
 * Stage 3: RTX 4090 rings the UDMA doorbell under hisi_ptt.
 *
 * CUDA side only — URMA lives in gpu_db_urma.c (gcc) so nvcc never parses
 * udma_u_common.h / arm_neon.h.
 *
 * WARNING: without host PAB 0x01DC4403, a GPU doorbell write can hang the box.
 * Capture script requires GDA_GPU_DB=1.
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

static int check_gpu_bdf(void)
{
	const char *expected = getenv("GDA_EXPECT_BDF");
	char actual[32] = {0}, canonical[48];
	unsigned int domain, bus, slot, function;
	int end = 0;

	if (!expected)
		return 0;
	if (cudaDeviceGetPCIBusId(actual, sizeof(actual), 0) != cudaSuccess)
		return -1;
	if (sscanf(actual, "%x:%x:%x.%x%n", &domain, &bus, &slot, &function, &end) != 4) {
		domain = 0;
		if (sscanf(actual, "%x:%x.%x%n", &bus, &slot, &function, &end) != 3)
			end = 0;
	}
	if (!end || actual[end])
		return -1;
	snprintf(canonical, sizeof(canonical), "%04x:%02x:%02x.%x", domain, bus, slot,
		 function);
	return strcasecmp(canonical, expected) == 0 ? 0 : -1;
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
	const char *dev = argc > 1 ? argv[1] : "udmac1d1e2";
	uint32_t eid = argc > 2 ? (uint32_t)atoi(argv[2]) : 0;
	const char *mode_s = getenv("GDA_DB_MODE");
	const char *trigger = getenv("NS_PROBE_TRIGGER");
	unsigned long outer = env_ul("GDA_FLOOD_OUTER", FLOOD_OUTER);
	unsigned long inner = env_ul("GDA_FLOOD_INNER", FLOOD_INNER);
	unsigned long flush = env_ul("NS_PROBE_FLUSH", DEFAULT_FLUSH);
	void *db_page = NULL, *db_gpu = NULL, *sink = NULL, *sink_gpu = NULL;
	uintptr_t db_off = 0;
	uint64_t sink_pa = 0;
	char bus[32] = "";
	cudaError_t e;
	int mode = 0;
	unsigned long chunk;

	if (argc == 2 && !strcmp(argv[1], "--check-bdf"))
		return check_gpu_bdf() == 0 ? (getenv("GDA_EXPECT_BDF") ? 0 : 2) : 1;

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

	if (check_gpu_bdf() != 0)
		return 1;
	if (cudaSetDevice(0) != cudaSuccess) {
		LOG("[cuda] cudaSetDevice failed\n");
		return 1;
	}
	cudaDeviceGetPCIBusId(bus, sizeof(bus), 0);
	LOG("[cuda] device 0 at %s\n", bus);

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
	LOG("[db] target is UDMA doorbell (IoMemory); PA from kernel/iomem if needed\n");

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

	e = cudaHostRegister(db_page, pg,
			     cudaHostRegisterIoMemory | cudaHostRegisterMapped);
	LOG("[db] cudaHostRegister(IoMemory) rc=%d (%s)\n", (int)e,
	    cudaGetErrorString(e));
	if (e != cudaSuccess) {
		LOG("[db] REG_REFUSED: GeForce/CUDA refused IoMemory on doorbell page\n");
		LOG("[db] ==== nothing was sent to the doorbell ====\n");
		return 3;
	}
	if (cudaHostGetDevicePointer(&db_gpu, db_page, 0) != cudaSuccess) {
		LOG("[db] get device pointer failed\n");
		return 1;
	}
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
