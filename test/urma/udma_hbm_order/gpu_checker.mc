/*
 * GPU 侧常驻校验算子。
 *
 * GDA 场景里真正的消费者是 GPU 自己：它读 HBM 不经过 PCIe，
 * 所以不像 CPU 那样"读会把前面的 posted 写推下去"。
 * 要回答"UDMA 写 HBM 有没有保序"，只有这个算子说了算。
 *
 * 协议（ctrl 在 pinned host 内存里，host 与 GPU 都能看见，全部 32 位）：
 *   ctrl[0] cmd        host 写本轮序号 (>=1)；CTRL_STOP 表示退出
 *   ctrl[1] done       GPU 回写它处理完的 cmd
 *   ctrl[2] bad        本轮不匹配的字数
 *   ctrl[3] slot       host 写本轮期望的 slot
 *   ctrl[4] bad_off_lo 第一个不匹配的字节偏移（低 32 位）
 *   ctrl[5] bad_lo     该处读到的值 低 32 位
 *   ctrl[6] bad_hi     该处读到的值 高 32 位
 *
 * host 写 cmd 就是"敲门铃"。算子自旋等 cmd 变化，立刻校验窗口。
 *
 * 期望值与 host 侧一致：字节偏移 off 处的 8 字节 = (slot+1)<<48 | (off/8)。
 */
#include <mcr/mc_runtime.h>

#define CTRL_STOP 0xFFFFFFFFu
#define CHECK_THREADS 256

/*
 * 全部用 volatile 读：防止编译器把 HBM 的值在寄存器里留到下一轮，
 * 也防止把自旋读优化掉。注意这只绕开编译器和 L1，绕不开 L2 —— 若
 * MetaX 的 L2 会缓存 HBM 且 inbound PCIe 写不作废它，算子会读到自己
 * 缓存里的旧值。用 -D 加大延迟后仍然报错，就说明是缓存而不是乱序。
 */
__global__ void checker_kernel(volatile unsigned int *ctrl,
                               const unsigned long long *hbm,
                               unsigned long long win_off,
                               unsigned int nwords)
{
    __shared__ unsigned int s_bad;
    unsigned int tid = threadIdx.x;
    unsigned int last = 0;

    for (;;) {
        unsigned int cmd;

        if (tid == 0) {
            do {
                cmd = ctrl[0];
            } while (cmd == last);
            s_bad = 0;
        }
        __syncthreads();
        cmd = ctrl[0];
        if (cmd == CTRL_STOP)
            return;

        {
            volatile const unsigned long long *p =
                (volatile const unsigned long long *)hbm;
            unsigned long long base = (unsigned long long)(ctrl[3] + 1) << 48;
            unsigned long long w0 = win_off / 8ull;

            __threadfence_system();
            for (unsigned int k = tid; k < nwords; k += CHECK_THREADS) {
                unsigned long long idx = w0 + k;
                unsigned long long got = p[idx];

                if (got != (base | idx)) {
                    if (atomicAdd((unsigned int *)&s_bad, 1u) == 0u) {
                        ctrl[4] = (unsigned int)(idx * 8ull);
                        ctrl[5] = (unsigned int)got;
                        ctrl[6] = (unsigned int)(got >> 32);
                    }
                }
            }
        }
        __syncthreads();

        if (tid == 0) {
            ctrl[2] = s_bad;
            __threadfence_system();
            ctrl[1] = cmd;   /* 回执必须最后写 */
            __threadfence_system();
            last = cmd;
        }
        __syncthreads();
    }
}

static mcStream_t g_stream;
static int g_running;

/*
 * 启动常驻算子。必须跑在独立 stream 上并立刻返回，
 * host 后面只通过 ctrl 与它通信，中途不能 mcDeviceSynchronize。
 */
extern "C" int gpu_checker_start(void *dctrl, void *dhbm,
                                 unsigned long long win_off,
                                 unsigned int nwords)
{
    mcError_t e;

    if (g_running)
        return 0;
    e = mcStreamCreate(&g_stream);
    if (e != mcSuccess) {
        printf("[gpu-chk] mcStreamCreate %d\n", (int)e);
        return -1;
    }
    checker_kernel<<<1, CHECK_THREADS, 0, g_stream>>>(
        (volatile unsigned int *)dctrl, (const unsigned long long *)dhbm,
        win_off, nwords);
    e = mcGetLastError();
    if (e != mcSuccess) {
        printf("[gpu-chk] launch %d\n", (int)e);
        return -2;
    }
    g_running = 1;
    return 0;
}

/* host 写完 CTRL_STOP 之后调用，等算子退出。 */
extern "C" int gpu_checker_join(void)
{
    mcError_t e;

    if (!g_running)
        return 0;
    e = mcStreamSynchronize(g_stream);
    g_running = 0;
    (void)mcStreamDestroy(g_stream);
    if (e != mcSuccess) {
        printf("[gpu-chk] stream sync %d\n", (int)e);
        return -1;
    }
    return 0;
}
