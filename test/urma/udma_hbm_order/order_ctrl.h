/*
 * host 与 GPU 校验算子共用的控制块布局（pinned host 内存，一页，全部 32 位）。
 *
 *   [CTRL_CMD]     host 写本轮序号 (>=1) 即敲门铃；CTRL_STOP 表示退出
 *   [CTRL_SLOT]    本轮期望的 slot
 *   [CTRL_REGION]  本轮要校验的 HBM 区域号（流水线深度 Q 时有 Q 个区域）
 *   [CTRL_SEEN]    block 0 看到门铃、开始读 HBM 之前回写的 cmd，用来量门铃延迟
 *
 * host 写的字段和 GPU 写的字段分在不同的 64B cache line：host 做 cache
 * clean 时不会把 GPU 刚写的值盖掉。
 *
 * 每个 block 一条回执记录，位于 CTRL_BLK_BASE + b * CTRL_BLK_STRIDE：
 *   [BLK_DONE] 处理完的 cmd，必须最后写
 *   [BLK_BAD]  本 block 不匹配的字数
 *   [BLK_OFF]  本 block 第一个不匹配处在区域内的字节偏移
 *   [BLK_LO] / [BLK_HI]  该处读到的值
 *
 * 期望值：区域内字节偏移 off 处的 8 字节 = (slot+1)<<48 | (off/8)。
 */
#ifndef ORDER_CTRL_H
#define ORDER_CTRL_H

#define CTRL_CMD 0
#define CTRL_SLOT 1
#define CTRL_REGION 2
#define CTRL_STOP 0xFFFFFFFFu

#define CTRL_SEEN 16

#define CTRL_BLK_BASE 32
#define CTRL_BLK_STRIDE 8
#define BLK_DONE 0
#define BLK_BAD 1
#define BLK_OFF 2
#define BLK_LO 3
#define BLK_HI 4

#define CHECK_BLOCKS 64
#define CHECK_THREADS 256

#endif
