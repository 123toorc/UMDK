/*
 * host 与 GPU 校验算子共用的约定。
 *
 * 算子按轮次 r = 0,1,2,... 依次处理，第 r 轮校验第 r%Q 个区域，期望 slot = r%K。
 * 它怎么知道第 r 轮可以查了，由 wait 决定：
 *
 *   WAIT_HOST  轮询 pinned host 内存里的 ctrl[CTRL_CMD] == r+1（CPU 写门铃）
 *   WAIT_HBM   轮询 HBM 里的 words[r%Q] == r+1（CPU 经 BAR 写门铃，或 UDMA 写 flag）
 *   WAIT_CQE   轮询 CQ 第 n0+r 项的 owner 位（CQ 在 DRAM 或 HBM）
 *
 * 控制块 ctrl（pinned host 内存，CTRL_BYTES，全部 32 位）：
 *   [CTRL_CMD]       WAIT_HOST 下的门铃；任何模式下写 CTRL_STOP 让算子退出
 *   [CTRL_ECHO]      算子启动时回写 CHECKER_ABI | poll，host 据此确认链接的算子是新编的
 *
 * 自己看信号的模式（flag / CQE）里，第 r+1..r+Q-1 轮的信号可能在 host 收完第 r 轮
 * 回执之前就到了，快的 block 会超前最多 Q-1 轮。所以 SEEN 和回执都按 r%Q 分槽，
 * 第 r 轮的槽要到第 r+Q 轮才会被复用，而那一轮的 WR 在 host 收完第 r 轮之后才发。
 *
 *   SEEN 槽 CTRL_SEEN_AT(r%Q)：block 0 看到第 r 轮信号、开始读 HBM 之前写
 *     [SEEN_R]   r+1，最后写
 *     [SEEN_DW0] WAIT_CQE 时看到的 CQE 第 0 个字（含 status）
 *     [SEEN_DW1] WAIT_CQE 时看到的 CQE 第 1 个字（低 16 位 = entry_idx）
 *   回执槽 CTRL_BLK_AT(r%Q, b)，每个 block 一条：
 *     [BLK_DONE] 处理完的 r+1，必须最后写
 *     [BLK_BAD]  本 block 不匹配的字数
 *     [BLK_OFF]  本 block 第一个不匹配处在区域内的字节偏移
 *     [BLK_LO] / [BLK_HI]  该处读到的值
 *
 * host 写的字段和 GPU 写的字段分在不同的 64B cache line：host 做 cache
 * clean 时不会把 GPU 刚写的值盖掉。
 *
 * 期望值：区域内字节偏移 off 处的 8 字节 = (slot+1)<<48 | (off/8)。
 */
#ifndef ORDER_CTRL_H
#define ORDER_CTRL_H

#define CTRL_CMD 0
#define CTRL_STOP 0xFFFFFFFFu

#define CTRL_ECHO 16

#define CTRL_MAX_Q 32
#define CTRL_SEEN_BASE 64
#define CTRL_SEEN_STRIDE 4
#define SEEN_R 0
#define SEEN_DW0 1
#define SEEN_DW1 2
#define CTRL_SEEN_AT(q) (CTRL_SEEN_BASE + (q) * CTRL_SEEN_STRIDE)
#define CHECKER_ABI 0xC4EC0300u

#define CTRL_BLK_BASE 256
#define CTRL_BLK_STRIDE 8
#define CTRL_BLK_AT(q, b) (CTRL_BLK_BASE + ((q) * CHECK_BLOCKS + (b)) * CTRL_BLK_STRIDE)
#define BLK_DONE 0
#define BLK_BAD 1
#define BLK_OFF 2
#define BLK_LO 3
#define BLK_HI 4

#define CHECK_BLOCKS 64
#define CHECK_THREADS 256

#define CTRL_BYTES (128u << 10)

#define WAIT_HOST 0
#define WAIT_HBM 1
#define WAIT_CQE 2

/*
 * CQE 第 0 个字：bit2 = owner，bit24..31 = status。
 * 第 1 个字低 16 位 entry_idx = 完成的 WQE 在 SQ 里的位置，用来认 WR。
 * 第 5/6 个字 user_data 是 provider 的 SQ 队列指针，不是 WR 的 user_ctx。
 */
#define CQE_OWNER_SHIFT 2
#define CQE_STATUS_SHIFT 24
#define CQE_IDX_DW 1
#define CQE_IDX_MASK 0xFFFFu
#define CQE_UDL_DW 5

/*
 * GPU 怎么读它轮询的那个字（HBM 门铃/flag、CQE）：
 *   POLL_VOLATILE  普通 volatile 读
 *   POLL_FENCE     每次读之前 __threadfence_system()
 *   POLL_CAS       atomicCAS(p, 不可能的值, 同值)：在原子单元里读，不写
 * host 内存（门铃、DRAM 里的 CQ）一律 volatile，不对 host 内存做原子操作。
 */
#define POLL_VOLATILE 0
#define POLL_FENCE 1
#define POLL_CAS 2

/* 地址一律用 64 位整数传，gcc 与 mxcc 两边布局一致 */
struct checker_args {
	unsigned long long ctrl;   /* GPU 侧可访问的 ctrl 地址 */
	unsigned long long hbm;    /* HBM 缓冲区起始 */
	unsigned long long words;  /* WAIT_HBM：HBM 里的门铃/flag 字数组 */
	unsigned long long cq;     /* WAIT_CQE：GPU 侧可访问的 CQ 起始 */
	unsigned long long region_words;
	unsigned long long win_word0;
	unsigned int nwords;
	unsigned int slots;
	unsigned int qdepth;
	unsigned int wait;
	unsigned int cq_stride;    /* CQE 大小，字节 */
	unsigned int cq_cnt;       /* CQ 项数，2 的幂 */
	unsigned int cq_n0;        /* 第 0 轮对应的 CQ 序号 */
	unsigned int poll;         /* POLL_* */
};

#endif
