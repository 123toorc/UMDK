/*
 * GPU 侧常驻校验算子。
 *
 * GDA 场景里真正的消费者是 GPU 自己：host 敲门铃（写 pinned host 内存），
 * 算子看到后立刻读 HBM 校验，读 HBM 本身不经过 PCIe。
 *
 * CHECK_BLOCKS 个 block 常驻，各自自旋等门铃，按 grid-stride 分摊整个
 * 校验范围，各自写回执。host 等齐所有 block 的回执才算一轮结束。
 * 不对 host 内存做系统级原子操作（PCIe 上不一定支持），计数在 host 侧汇总。
 *
 * 每个字只读一次，读到什么就判什么，不重读、不等它变对。
 * 协议与期望值见 order_ctrl.h。
 */
#include <mcr/mc_runtime.h>

#include "order_ctrl.h"

/*
 * 全部用 volatile 读：防止编译器把 HBM 的值在寄存器里留到下一轮，
 * 也防止把自旋读优化掉。注意这只绕开编译器和 L1，绕不开 L2 —— 若
 * MetaX 的 L2 会缓存 HBM 且 inbound PCIe 写不作废它，算子会读到自己
 * 缓存里的旧值。用 -D 加大延迟后仍然报错，就说明是缓存而不是乱序。
 */
__global__ void checker_kernel(volatile unsigned int *ctrl,
                               const unsigned long long *hbm,
                               unsigned long long region_words,
                               unsigned long long win_word0,
                               unsigned int nwords)
{
    __shared__ unsigned int s_cmd, s_slot, s_region;
    __shared__ unsigned int s_bad, s_off, s_lo, s_hi;
    volatile unsigned int *blk = ctrl + CTRL_BLK_BASE + blockIdx.x * CTRL_BLK_STRIDE;
    unsigned int tid = threadIdx.x;
    unsigned int gtid = blockIdx.x * blockDim.x + tid;
    unsigned int nthr = gridDim.x * blockDim.x;
    unsigned int last = 0;

    for (;;) {
        if (tid == 0) {
            unsigned int cmd;

            do {
                cmd = ctrl[CTRL_CMD];
            } while (cmd == last);
            s_cmd = cmd;
            s_slot = ctrl[CTRL_SLOT];
            s_region = ctrl[CTRL_REGION];
            if (blockIdx.x == 0) {
                ctrl[CTRL_SEEN] = cmd;
                __threadfence_system();
            }
            s_bad = 0;
            s_off = 0;
            s_lo = 0;
            s_hi = 0;
        }
        __syncthreads();
        if (s_cmd == CTRL_STOP)
            return;

        {
            volatile const unsigned long long *p =
                (volatile const unsigned long long *)hbm + s_region * region_words;
            unsigned long long base = (unsigned long long)(s_slot + 1) << 48;

            __threadfence_system();
            for (unsigned int k = gtid; k < nwords; k += nthr) {
                unsigned long long idx = win_word0 + k;
                unsigned long long got = p[idx];

                if (got != (base | idx)) {
                    if (atomicAdd((unsigned int *)&s_bad, 1u) == 0u) {
                        s_off = (unsigned int)(idx * 8ull);
                        s_lo = (unsigned int)got;
                        s_hi = (unsigned int)(got >> 32);
                    }
                }
            }
        }
        __syncthreads();

        if (tid == 0) {
            blk[BLK_BAD] = s_bad;
            blk[BLK_OFF] = s_off;
            blk[BLK_LO] = s_lo;
            blk[BLK_HI] = s_hi;
            __threadfence_system();
            blk[BLK_DONE] = s_cmd;   /* 回执必须最后写 */
            __threadfence_system();
            last = s_cmd;
        }
        __syncthreads();
    }
}

static mcStream_t g_stream;
static int g_running;

/*
 * 启动常驻算子。必须跑在独立 stream 上并立刻返回，
 * host 后面只通过 ctrl 与它通信，中途不能 mcDeviceSynchronize。
 * 所有 block 必须同时驻留，CHECK_BLOCKS 不要超过 SM 数能容纳的量。
 */
extern "C" int gpu_checker_start(void *dctrl, void *dhbm,
                                 unsigned long long region_bytes,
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
    checker_kernel<<<CHECK_BLOCKS, CHECK_THREADS, 0, g_stream>>>(
        (volatile unsigned int *)dctrl, (const unsigned long long *)dhbm,
        region_bytes / 8ull, win_off / 8ull, nwords);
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
