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

/*
 * 门铃洪泛。每敲一次门铃，夹 inner 次自有 DRAM 页的写。
 *
 * 门铃那条 TLP 不能是流里的最后一条：perf 要攒够水位才落盘，后面没有流量的话
 * 它就一直躺在环里，机器一挂就全没了。夹在中间的 DRAM 写负责持续把缓冲推出去。
 *
 * 比例也要留余量。每条 posted 写在 CHI 侧仍占 RN-I 的 tracker，卡住的条目攒满
 * 之后整条路就停了，所以门铃的密度要低，让前几条有机会先落盘。
 *
 * mode：0 不碰门铃（整条链路的彩排），1 写门铃，2 读门铃。读出来的值写回
 * filler 页，免得编译器把读优化掉。
 */
__global__ void flood_db_kernel(unsigned int *db, unsigned int *dram,
				unsigned long outer, unsigned long inner, int mode)
{
	for (unsigned long i = 0; i < outer; i++) {
		if (mode == 1)
			((volatile unsigned int *)db)[0] = 0x5AA50000u + (unsigned int)i;
		else if (mode == 2)
			((volatile unsigned int *)dram)[1] = ((volatile unsigned int *)db)[0];
		__threadfence_system();
		for (unsigned long j = 0; j < inner; j++) {
			((volatile unsigned int *)dram)[0] = 0xD4A40000u + (unsigned int)j;
			__threadfence_system();
		}
	}
}

extern "C" int gpu_flood_doorbell(void *db_ptr, void *dram_ptr,
				  unsigned long outer, unsigned long inner, int mode)
{
	mcError_t e = mcSetDevice(0);

	if (e != mcSuccess) {
		LOG("[k] mcSetDevice %d\n", (int)e);
		return -1;
	}

	LOG("[k] flood launch db=%p dram=%p outer=%lu inner=%lu mode=%d\n",
	    db_ptr, dram_ptr, outer, inner, mode);
	flood_db_kernel<<<1, 1>>>((unsigned int *)db_ptr, (unsigned int *)dram_ptr,
				  outer, inner, mode);
	e = mcGetLastError();
	if (e != mcSuccess) {
		LOG("[k] flood launch err %d\n", (int)e);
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
