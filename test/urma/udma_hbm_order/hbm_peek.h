/* SPDX-License-Identifier: GPL-2.0 OR MIT */
/*
 * hbm_peek：把一段物理地址（GPU BAR 上的 HBM）ioremap 并 mmap 给用户态，
 * 用户态 udma_order_test 通过它在 CPU 侧直接读 HBM。
 * 内核模块与用户程序共用本头文件。
 */
#ifndef HBM_PEEK_H
#define HBM_PEEK_H

#ifdef __KERNEL__
#include <linux/ioctl.h>
#include <linux/types.h>
#else
#include <stdint.h>
#include <sys/ioctl.h>
typedef uint64_t __u64;
#endif

#define HBM_PEEK_DEV "/dev/hbm_peek"

struct hbm_peek_win {
	__u64 pa;   /* 窗口起始物理地址，4K 对齐 */
	__u64 size; /* 窗口大小，4K 整数倍 */
};

struct hbm_peek_rd {
	__u64 off; /* 窗口内偏移，8 字节对齐 */
	__u64 val; /* 输出：内核 readq 读到的值 */
};

#define HBM_PEEK_MAGIC 'H'
/* 设置窗口：内核 ioremap(pa, size)，之后 mmap 映射的就是这段 */
#define HBM_PEEK_SET  _IOW(HBM_PEEK_MAGIC, 1, struct hbm_peek_win)
/* 内核侧 readq，用来和用户态 mmap 读的结果交叉核对 */
#define HBM_PEEK_READ _IOWR(HBM_PEEK_MAGIC, 2, struct hbm_peek_rd)

#endif
