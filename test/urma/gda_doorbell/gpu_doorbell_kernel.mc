/*
 * P0-1 GPU 侧。
 *
 * gpu_write_u32_and_sync：写门铃。dry run 不调用。
 * gpu_poke_dram：只用于自有 DRAM 页。写一个 pattern，再读回来放到 ptr[1]。
 */
#include <mcr/mc_runtime.h>
#include <stdio.h>

#define LOG(...) do { printf(__VA_ARGS__); fflush(stdout); } while (0)

__global__ void write_u32_kernel(unsigned int *ptr, unsigned int value)
{
	*ptr = value;
	__threadfence_system();
}

__global__ void poke_dram_kernel(unsigned int *ptr, unsigned int value)
{
	unsigned int v;

	ptr[0] = value;
	__threadfence_system();
	v = ((volatile unsigned int *)ptr)[0];
	ptr[1] = v;
	__threadfence_system();
	printf("[dev] dram write 0x%08x gpu-read 0x%08x\n", value, v);
}

/*
 * 连续写同一个字，不同步。
 * 两个用途：让 CPU 在 kernel 运行期间轮询，判断写是直达还是 synchronize 时回拷；
 * 以及把 PTT 的 TLP 流量打满，单次 8 字节的写在 trace 里抓不到。
 */
__global__ void stream_dram_kernel(unsigned int *ptr, unsigned int base, unsigned long iters)
{
	for (unsigned long i = 0; i < iters; i++) {
		((volatile unsigned int *)ptr)[0] = base + (unsigned int)i;
		__threadfence_system();
	}
}

extern "C" int gpu_write_u32_and_sync(void *gpu_ptr, unsigned int value)
{
	mcError_t e = mcSetDevice(0);

	if (e != mcSuccess) {
		LOG("[k] mcSetDevice %d\n", (int)e);
		return -1;
	}

	write_u32_kernel<<<1, 1>>>((unsigned int *)gpu_ptr, value);
	e = mcGetLastError();
	if (e != mcSuccess) {
		LOG("[k] launch err %d\n", (int)e);
		return -2;
	}

	e = mcDeviceSynchronize();
	if (e != mcSuccess) {
		LOG("[k] sync err %d\n", (int)e);
		return -3;
	}
	return 0;
}

extern "C" int gpu_poke_dram(void *gpu_ptr, unsigned int value)
{
	mcError_t e = mcSetDevice(0);

	if (e != mcSuccess) {
		LOG("[k] mcSetDevice %d\n", (int)e);
		return -1;
	}

	LOG("[k] poke_dram launch ptr=%p value=0x%08x\n", gpu_ptr, value);
	poke_dram_kernel<<<1, 1>>>((unsigned int *)gpu_ptr, value);
	e = mcGetLastError();
	if (e != mcSuccess) {
		LOG("[k] poke launch err %d\n", (int)e);
		return -2;
	}

	LOG("[k] poke_dram syncing...\n");
	e = mcDeviceSynchronize();
	if (e != mcSuccess) {
		LOG("[k] poke sync err %d\n", (int)e);
		return -3;
	}
	LOG("[k] poke_dram done\n");
	return 0;
}

extern "C" int gpu_stream_dram_start(void *gpu_ptr, unsigned int base, unsigned long iters)
{
	mcError_t e = mcSetDevice(0);

	if (e != mcSuccess) {
		LOG("[k] mcSetDevice %d\n", (int)e);
		return -1;
	}

	LOG("[k] stream_dram launch ptr=%p base=0x%08x iters=%lu\n", gpu_ptr, base, iters);
	stream_dram_kernel<<<1, 1>>>((unsigned int *)gpu_ptr, base, iters);
	e = mcGetLastError();
	if (e != mcSuccess) {
		LOG("[k] stream launch err %d\n", (int)e);
		return -2;
	}
	return 0;
}

extern "C" int gpu_stream_dram_wait(void)
{
	mcError_t e = mcDeviceSynchronize();

	if (e != mcSuccess) {
		LOG("[k] stream sync err %d\n", (int)e);
		return -3;
	}
	LOG("[k] stream_dram done\n");
	return 0;
}
