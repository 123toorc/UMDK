/*
 * GPU 侧常驻校验算子。
 *
 * CHECK_BLOCKS 个 block 常驻，按轮次依次处理。每个 block 的 thread 0 各自
 * 等第 r 轮的信号（门铃、HBM flag 或 CQE，见 order_ctrl.h），然后整个 grid
 * 按 grid-stride 分摊读完第 r%Q 个区域，各自写回执。host 等齐所有 block
 * 的回执才算一轮结束。
 *
 * 每个字只读一次，读到什么就判什么，不重读、不等它变对。
 * 不对 host 内存做系统级原子操作（PCIe 上不一定支持），计数在 host 侧汇总。
 */
#include <mcr/mc_runtime.h>

#include "order_ctrl.h"

/*
 * 数据一律 volatile 读，防止编译器把值留在寄存器里或把自旋读优化掉。
 * 轮询的那个字按 a.poll 读。实测（MetaX）：普通 volatile 和 atomicCAS 轮询 HBM
 * 里的字时，GPU 一直看到它第一次读到的值，外部（BAR / UDMA）后来写进去的值
 * 看不到；每次读之前 __threadfence_system() 才能看到。所以每轮开始扫数据前
 * 也先做一次 __threadfence_system()。
 */
#define CAS_NEVER64 0xC0FFEE00DEADBEEFull
#define CAS_NEVER32 0xDEADBEEFu

static __device__ __forceinline__ unsigned long long poll64(const volatile unsigned long long *p,
                                                            unsigned int how)
{
    if (how == POLL_CAS)
        return atomicCAS((unsigned long long *)p, CAS_NEVER64, CAS_NEVER64);
    if (how == POLL_FENCE)
        __threadfence_system();
    return *p;
}

static __device__ __forceinline__ unsigned int poll32(const volatile unsigned int *p,
                                                      unsigned int how)
{
    if (how == POLL_CAS)
        return atomicCAS((unsigned int *)p, CAS_NEVER32, CAS_NEVER32);
    if (how == POLL_FENCE)
        __threadfence_system();
    return *p;
}

__global__ void checker_kernel(struct checker_args a)
{
    __shared__ unsigned int s_stop;
    __shared__ unsigned int s_bad, s_off, s_lo, s_hi;
    volatile unsigned int *ctrl = (volatile unsigned int *)a.ctrl;
    const volatile unsigned long long *hbm = (const volatile unsigned long long *)a.hbm;
    const volatile unsigned long long *words = (const volatile unsigned long long *)a.words;
    const volatile unsigned char *cq = (const volatile unsigned char *)a.cq;
    unsigned int tid = threadIdx.x;
    unsigned int gtid = blockIdx.x * blockDim.x + tid;
    unsigned int nthr = gridDim.x * blockDim.x;

    if (blockIdx.x == 0 && tid == 0) {
        ctrl[CTRL_ECHO] = CHECKER_ABI | a.poll;
        __threadfence_system();
    }

    for (unsigned int r = 0;; r++) {
        unsigned int q = r % a.qdepth;
        volatile unsigned int *blk = ctrl + CTRL_BLK_AT(q, blockIdx.x);

        if (tid == 0) {
            unsigned int dw0 = 0, dw1 = 0;

            s_stop = 0;
            for (unsigned int spin = 0;; spin++) {
                if (a.wait == WAIT_HOST) {
                    unsigned int c = ctrl[CTRL_CMD];

                    if (c == CTRL_STOP) {
                        s_stop = 1;
                        break;
                    }
                    if (c == r + 1)
                        break;
                    continue;
                }
                if (a.wait == WAIT_HBM) {
                    if (poll64(&words[q], a.poll) == (unsigned long long)r + 1) {
                        __threadfence();
                        break;
                    }
                } else {
                    unsigned int n = a.cq_n0 + r;
                    const volatile unsigned int *e = (const volatile unsigned int *)
                        (cq + (unsigned long long)(n & (a.cq_cnt - 1)) * a.cq_stride);

                    dw0 = poll32(&e[0], a.poll);
                    if (((dw0 >> CQE_OWNER_SHIFT) & 1u) != ((n / a.cq_cnt) & 1u)) {
                        __threadfence();
                        dw1 = poll32(&e[CQE_IDX_DW], a.poll);
                        break;
                    }
                }
                if ((spin & 1023u) == 1023u && ctrl[CTRL_CMD] == CTRL_STOP) {
                    s_stop = 1;
                    break;
                }
            }
            if (!s_stop && blockIdx.x == 0) {
                volatile unsigned int *seen = ctrl + CTRL_SEEN_AT(q);

                seen[SEEN_DW0] = dw0;
                seen[SEEN_DW1] = dw1;
                __threadfence_system();
                seen[SEEN_R] = r + 1;
                __threadfence_system();
            }
            s_bad = 0;
            s_off = 0;
            s_lo = 0;
            s_hi = 0;
        }
        __syncthreads();
        if (s_stop)
            return;
        __threadfence_system();

        {
            const volatile unsigned long long *p = hbm + (unsigned long long)q * a.region_words;
            unsigned long long base = (unsigned long long)(r % a.slots + 1) << 48;

            for (unsigned int k = gtid; k < a.nwords; k += nthr) {
                unsigned long long idx = a.win_word0 + k;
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
            blk[BLK_DONE] = r + 1;   /* 回执必须最后写 */
            __threadfence_system();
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
extern "C" int gpu_checker_start(const struct checker_args *a)
{
    mcError_t e;

    if (g_running)
        return 0;
    e = mcStreamCreate(&g_stream);
    if (e != mcSuccess) {
        printf("[gpu-chk] mcStreamCreate %d\n", (int)e);
        return -1;
    }
    checker_kernel<<<CHECK_BLOCKS, CHECK_THREADS, 0, g_stream>>>(*a);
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
