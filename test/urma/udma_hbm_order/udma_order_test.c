/*
 * udma_order_test：UDMA 写 HBM 之后，消费者看到完成信号时能不能读到新数据。
 *
 * 单进程自环。URMA 只用来建 jetty/seg（一次性），每轮循环纯 UDMA 硬件搬运：
 *   WRITE  src[i%K] (DDR, S 字节) -> HBM 第 i%Q 个区域，complete_enable=1
 *
 * HBM 第 w 个 8 字节字 = (slot+1) << 48 | w，slot = i % K。
 * 读到旧值时高 16 位的 tag 直接说明落后几轮。
 *
 * 模式（-m）按"谁发现数据到了、谁读 HBM"划分：
 *
 *   cpu-read     CPU 轮询 CQE -> CPU 经 BAR 读 HBM。
 *                PCIe 不许读越过前面的 posted 写，这个读会把在飞的写推下去，
 *                所以真正的探针是第一次读的延迟，明显高于空闲基线就说明
 *                CQE 可见时数据还没落地。
 *
 *   cpu-db-dram  CPU 轮询 CQE -> CPU 写 DRAM 里的门铃 -> GPU 轮询 DRAM 看到后读 HBM。
 *                GPU 读 host 内存的回包也会把前面的写推下去，且门铃可见要几十微秒。
 *
 *   cpu-db-hbm   CPU 轮询 CQE -> CPU 经 BAR 往 HBM 写门铃 -> GPU 轮询本地 HBM 后读 HBM。
 *                门铃是 posted 写，和 UDMA 的数据写汇到同一个下行口，验证"写也能保序"。
 *                GPU 读本地显存，盲区约 1 微秒。
 *
 *   gpu-cq-dram  GPU 直接轮询 DRAM 里的 CQ，看到 CQE 后读 HBM，CPU 不参与判断。
 *
 *   gpu-cq-hbm   CQ 放进 HBM（STARS/CCU/UCP 类型 JFC 的自定义 CQE 基地址），
 *                GPU 轮询本地 HBM 里的 CQE 后读 HBM。类 GDA：完全没有外力 flush，
 *                只有 UDMA 自己的写顺序和 GPU 内部的可见性。
 *
 *   gpu-flag     数据 WR + flag WR 都写 HBM，GPU 轮询本地 HBM 里的 flag 后读 HBM。
 *                这是对打时接收端的真实形态；测的是两个 WR 之间的顺序（-O 选 flag
 *                的 place_order）加上 GPU 内部的可见性。
 *
 *   neg-dram / neg-hbm  负对照：发完 WR 不等 CQE，立刻写 DRAM / HBM 门铃。
 *                数据必定还在飞，必须报错，否则检测器无效。neg-hbm 的盲区最小。
 *
 * 旧名字仍可用：cpu = cpu-read，gpu = cpu-db-dram，neg = neg-dram。
 *
 * HBM 布局：Q 个 S 大小的数据区域，之后是 1MB 的辅助区：
 *   aux + 0       每个区域一个 8 字节门铃/flag 字（第 i 轮写 i+1）
 *   aux + 512K    gpu-cq-hbm 的 CQ
 *
 * 校验窗口 = 每个区域最后 W 字节（-w）。GPU 校验默认整个区域；cpu-read 每次
 * 读都要过 PCIe，默认只看 64K。需要 CPU 映射 HBM 的模式（cpu-read、*-hbm 的门铃
 * 与 CQ）用 /dev/hbm_peek，物理地址默认从 dmesg 的 GPU-TRACE 行自动识别。
 *
 * -q 流水线深度：HBM 分 Q 个区域，同时有 Q 个 WR 在飞，校验第 i 轮时后面
 * Q-1 个 WR 还在写。同时检查 CQE 是否严格按提交顺序回来。
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include "urma_api.h"
#include "hbm_peek.h"
#include "order_ctrl.h"

#define PG 4096UL
#define TAG_SHIFT 48
#define IDX_MASK ((1ULL << TAG_SHIFT) - 1)
#define STALE_TIMEOUT_NS 100000000ULL /* 100ms 仍不正确 => 判为“永远不到” */
#define WAIT_TIMEOUT_NS 2000000000ULL /* 等 flag / CQE 超时 2s */
#define MAX_DETAIL 16
#define NBUCKET 6
#define NRD 6
#define RD_BASE_SAMPLES 2000
#define PROGRESS_EVERY 1000

#define MC_HOST_REGISTER_MAPPED 0x02
#define MC_HOST_REGISTER_IOMEMORY 0x04
#define MAX_QDEPTH CTRL_MAX_Q

#define AUX_BYTES (1UL << 20)
#define AUX_CQ_OFF (512UL << 10)
#define FLAG_SLOTS 512
#define FLAG_BYTES (FLAG_SLOTS * 8UL)
#define JFC_DEPTH 512
#define SQ_DEPTH 128
#define JFC_CI_MASK ((1U << 22) - 1)
#define CAL_UCTX_A 0xCA11000000000001ULL
#define CAL_UCTX_B 0xCA11000000000002ULL

enum mode {
	M_CPU_READ,
	M_CPU_DB_DRAM,
	M_CPU_DB_HBM,
	M_GPU_CQ_DRAM,
	M_GPU_CQ_HBM,
	M_GPU_FLAG,
	M_NEG_DRAM,
	M_NEG_HBM,
	M_NR
};

enum db_kind { DB_NONE, DB_DRAM, DB_HBM };    /* CPU 写门铃的位置 */
enum win_kind { WIN_NONE, WIN_TAIL, WIN_AUX }; /* hbm_peek 映射 HBM 的哪一段 */

struct mode_info {
	const char *name;
	const char *alias;
	int wait;      /* GPU 算子的 WAIT_*；cpu-read 为 -1 */
	int db;
	int win;
	int cqe_first; /* host 先等到 CQE，再让消费者检查 */
	int neg;
	int pipeline;  /* 允许 -q */
	const char *desc;
};

static const struct mode_info modes[M_NR] = {
	[M_CPU_READ] = { "cpu-read", "cpu", -1, DB_NONE, WIN_TAIL, 1, 0, 0,
			 "CPU 轮询 CQE -> CPU 经 BAR 读 HBM" },
	[M_CPU_DB_DRAM] = { "cpu-db-dram", "gpu", WAIT_HOST, DB_DRAM, WIN_NONE, 1, 0, 1,
			    "CPU 轮询 CQE -> CPU 写 DRAM 门铃 -> GPU 轮询 DRAM 后读 HBM" },
	[M_CPU_DB_HBM] = { "cpu-db-hbm", NULL, WAIT_HBM, DB_HBM, WIN_AUX, 1, 0, 1,
			   "CPU 轮询 CQE -> CPU 经 BAR 写 HBM 门铃 -> GPU 轮询本地 HBM 后读 HBM" },
	[M_GPU_CQ_DRAM] = { "gpu-cq-dram", NULL, WAIT_CQE, DB_NONE, WIN_NONE, 0, 0, 1,
			    "GPU 直接轮询 DRAM 里的 CQ -> 读 HBM，CPU 不参与判断" },
	[M_GPU_CQ_HBM] = { "gpu-cq-hbm", NULL, WAIT_CQE, DB_NONE, WIN_AUX, 0, 0, 1,
			   "CQ 放进 HBM，GPU 轮询本地 HBM 里的 CQE -> 读 HBM（类 GDA）" },
	[M_GPU_FLAG] = { "gpu-flag", NULL, WAIT_HBM, DB_NONE, WIN_NONE, 0, 0, 1,
			 "数据 WR + flag WR 都写 HBM，GPU 轮询本地 HBM 里的 flag -> 读 HBM" },
	[M_NEG_DRAM] = { "neg-dram", "neg", WAIT_HOST, DB_DRAM, WIN_NONE, 0, 1, 0,
			 "负对照：不等 CQE，直接写 DRAM 门铃" },
	[M_NEG_HBM] = { "neg-hbm", NULL, WAIT_HBM, DB_HBM, WIN_AUX, 0, 1, 0,
			"负对照：不等 CQE，直接经 BAR 写 HBM 门铃" },
};

int gpu_checker_start(const struct checker_args *a);
int gpu_checker_join(void);

struct opts {
	const char *dev;
	uint32_t eid;
	int gpu;
	uint64_t size;
	uint64_t iters;
	int iters_set;
	uint64_t secs;     /* -t：跑这么多秒（到时不再发新 WR） */
	uint32_t slots;
	uint64_t win;
	int win_set;
	uint32_t qdepth;   /* 同时在飞的 WR 数，每个写各自的 HBM 区域 */
	uint64_t base_pa;
	uint64_t delay_ns; /* 看到信号后、第一次读之前空转这么久 */
	int order;         /* 数据 WR 的 place_order：0 无序 1 松序 2 强序 */
	int flag_order;    /* gpu-flag 里 flag WR 的 place_order */
	int jfc_id;        /* gpu-cq-hbm 用的 JFC ID，-1 = 从 dmesg 找 UCP 号段 */
	int poll;          /* GPU 轮询 HBM 里的字用的 POLL_*，-1 = 默认 */
	int cmo;           /* 门铃/回执的 cache line 每次都做 clean+invalidate */
	enum mode mode;
};

struct ctx {
	urma_context_t *uctx;
	urma_jfc_t *jfc;
	urma_jfr_t *jfr;
	urma_jetty_t *jetty;
	urma_target_jetty_t *tjetty;
	urma_token_id_t *hbm_tid;

	void *src;               /* DDR：K 份数据源，之后是 flag 源 */
	uint64_t *flag_src;
	void *hbm;               /* mcMalloc 得到的 GPU VA：Q 个区域 + 辅助区 */
	uint64_t hbm_bytes;
	uint64_t aux_off;        /* 辅助区在 HBM 缓冲区内的偏移 = Q * S */
	uint64_t hbm_pa;         /* HBM 缓冲区起始物理地址（用到 hbm_peek 时才有） */
	urma_target_seg_t *src_seg, *hbm_seg;
	urma_target_seg_t *hbm_tseg;

	int peek_fd;
	volatile uint64_t *win;  /* hbm_peek 映射的 CPU 地址 */
	uint64_t win_len;
	uint64_t win_hbm_off;    /* 映射在 HBM 缓冲区内的偏移 */
	volatile uint64_t *aux_bar; /* WIN_AUX：辅助区门铃字的 CPU 映射（可写） */
	uint64_t rd_base_ns;     /* 无 UDMA 流量时 BAR 读的最短延迟 */

	volatile uint32_t *ctrl; /* pinned host 内存，host 与 GPU 算子共用 */
	void *dctrl;             /* ctrl 的 GPU 侧地址 */
	int cmo;

	/* gpu-cq-*：GPU 直接看 CQ，host 只在回执之后推进 CI */
	volatile uint8_t *cq_host;
	uint64_t cq_gpu;
	uint32_t cq_stride, cq_cnt, cq_n;
	/* 第 n 项 CQE 的 entry_idx 应为 (e0 + n*d) & emask；emask=0 表示不核对 */
	uint32_t cq_e0, cq_d, cq_emask, cq_udl;
	volatile uint32_t *cq_db;
	void *cq_reg;
	int jfc_ucp;

	uint64_t tpost[MAX_QDEPTH];
};

struct stats {
	uint64_t checked;
	uint64_t stale;          /* 第一次读就是旧值的轮数 */
	uint64_t never;          /* 100ms 内都没变正确 */
	uint64_t bucket[NBUCKET];/* 旧值持续时间：<1us <10us <100us <1ms <100ms never */
	uint64_t max_ns;
	uint64_t wait_ns_sum;    /* 从发出到 CPU 看到信号的时间 */
	int detail;

	/*
	 * 看到信号后第一次 BAR 读的延迟。PCIe 规定读不能越过前面的 posted 写，
	 * 所以数据还在飞时，这次读会被排在写后面，延迟明显高于空闲基线。
	 * 读回来的值因此总是正确的 —— 延迟才是真正的探针。
	 */
	uint64_t rd_n, rd_sum, rd_min, rd_max;
	uint64_t rd_bucket[NRD];

	/* GPU 算子：报错的轮数，以及从信号到拿到回执的耗时 */
	uint64_t gpu_rounds, gpu_bad_rounds, gpu_bad_words;
	uint64_t gpu_lat_sum, gpu_lat_max;
	uint64_t seen_sum, seen_min, seen_max; /* 信号 -> host 看到 block 0 的 SEEN */
	uint64_t seen_bucket[NRD];

	uint64_t cqe_ooo;        /* CQE 的 user_ctx 与预期的 WR 序号不符，或 status 非 0 */
};

/* ---------------- 计时 ---------------- */

#if defined(__aarch64__)
static inline uint64_t ticks(void)
{
	uint64_t v;

	__asm__ volatile("isb; mrs %0, cntvct_el0" : "=r"(v));
	return v;
}

static uint64_t tick_hz(void)
{
	uint64_t v;

	__asm__ volatile("mrs %0, cntfrq_el0" : "=r"(v));
	return v;
}

static inline void rmb_ld(void)
{
	__asm__ volatile("dmb ld" ::: "memory");
}

/* 让之前对 Device 内存的写立刻发出去 */
static inline void wmb_dev(void)
{
	__asm__ volatile("dsb st" ::: "memory");
}

/* 把这条 cache line 写回内存并作废，EL0 可用（Linux 置了 SCTLR_EL1.UCI）。 */
static inline void cmo_line(const volatile void *p)
{
	__asm__ volatile("dc civac, %0\n\tdsb sy" ::"r"(p) : "memory");
}
#define HAVE_CMO 1
#else
static inline uint64_t ticks(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC_RAW, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ULL + ts.tv_nsec;
}

static uint64_t tick_hz(void)
{
	return 1000000000ULL;
}

static inline void rmb_ld(void)
{
	__atomic_thread_fence(__ATOMIC_ACQUIRE);
}

static inline void wmb_dev(void)
{
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
}

static inline void cmo_line(const volatile void *p)
{
	(void)p;
}
#define HAVE_CMO 0
#endif

static uint64_t g_hz;
static int g_dbg;

#define DBG(...) do { if (g_dbg) printf(__VA_ARGS__); } while (0)

/* 每种逐条明细（stale / gpu-stale / cqe-bad / cqe-ooo）最多打印几条 */
static int detail_cap(void)
{
	return g_dbg ? MAX_DETAIL : 3;
}

static inline uint64_t t2ns(uint64_t t)
{
	return (uint64_t)((__uint128_t)t * 1000000000ULL / g_hz);
}

/*
 * 计时自检：读延迟只有几百纳秒，必须先确认计数器配得上这个量级。
 *   - 打印频率与由此得到的单 tick 分辨率
 *   - 背靠背读两次计数器，得到测量本身的开销（结果的下限）
 *   - 与 CLOCK_MONOTONIC 对 100ms 做一次比对，确认频率没写错
 * 通用计时器是固定频率的系统计数器，不随 CPU 调频变化。
 */
static int timer_selfcheck(void)
{
	struct timespec a, b, req = { 0, 100000000L };
	uint64_t t0, t1, ov = ~0ULL, ref_ns, our_ns;
	double err;

	DBG("[time] cntfrq=%" PRIu64 " Hz -> 分辨率 %.1f ns/tick\n", g_hz, 1e9 / (double)g_hz);
	for (int k = 0; k < 10000; k++) {
		uint64_t x = ticks(), d;

		d = ticks() - x;
		if (d < ov)
			ov = d;
	}
	DBG("[time] 计时开销 %" PRIu64 " ns（测量下限）\n", t2ns(ov));

	clock_gettime(CLOCK_MONOTONIC, &a);
	t0 = ticks();
	nanosleep(&req, NULL);
	t1 = ticks();
	clock_gettime(CLOCK_MONOTONIC, &b);
	ref_ns = (uint64_t)(b.tv_sec - a.tv_sec) * 1000000000ULL + (b.tv_nsec - a.tv_nsec);
	our_ns = t2ns(t1 - t0);
	err = 100.0 * ((double)our_ns - (double)ref_ns) / (double)ref_ns;
	DBG("[time] 对 100ms 比对 CLOCK_MONOTONIC：本计数器 %" PRIu64 "ns vs %" PRIu64
	       "ns，偏差 %.3f%%\n", our_ns, ref_ns, err);
	if (err > 1.0 || err < -1.0) {
		fprintf(stderr, "[time] FAIL：计数器频率不可信，读延迟数据没有意义\n");
		return -1;
	}
	if (t2ns(1) > 100)
		fprintf(stderr, "[time] 注意：单 tick %" PRIu64 "ns，对几百纳秒的读延迟偏粗\n",
			t2ns(1));
	return 0;
}

/* ---------------- MACA ---------------- */

static int (*mc_set_device)(int);
static int (*mc_malloc)(void **, size_t);
static int (*mc_free)(void *);
static int (*mc_memset)(void *, int, size_t);
static int (*mc_dev_sync)(void);
static int (*mc_host_register)(void *, size_t, unsigned int);
static int (*mc_host_unregister)(void *);
static int (*mc_get_device_ptr)(void **, void *, unsigned int);

/* 程序已链接 -lmcruntime（算子需要），优先用已加载的那份，避免两份 runtime。 */
static void *maca_sym(void *h, const char *name)
{
	void *p = dlsym(RTLD_DEFAULT, name);

	return p ? p : (h ? dlsym(h, name) : NULL);
}

static int load_maca(void)
{
	void *h = NULL;

	if (!dlsym(RTLD_DEFAULT, "mcHostRegister")) {
		h = dlopen("libmcruntime.so", RTLD_NOW | RTLD_GLOBAL);
		if (!h) {
			fprintf(stderr, "dlopen libmcruntime.so: %s\n", dlerror());
			return -1;
		}
	}
	mc_set_device = (int (*)(int))maca_sym(h, "mcSetDevice");
	mc_malloc = (int (*)(void **, size_t))maca_sym(h, "mcMalloc");
	mc_free = (int (*)(void *))maca_sym(h, "mcFree");
	mc_memset = (int (*)(void *, int, size_t))maca_sym(h, "mcMemset");
	mc_dev_sync = (int (*)(void))maca_sym(h, "mcDeviceSynchronize");
	mc_host_register = (int (*)(void *, size_t, unsigned int))maca_sym(h, "mcHostRegister");
	mc_host_unregister = (int (*)(void *))maca_sym(h, "mcHostUnregister");
	mc_get_device_ptr =
	    (int (*)(void **, void *, unsigned int))maca_sym(h, "mcHostGetDevicePointer");
	if (!mc_set_device || !mc_malloc || !mc_free || !mc_host_register || !mc_get_device_ptr) {
		fprintf(stderr, "missing MACA symbols\n");
		return -1;
	}
	return 0;
}

/* ---------------- 数据格式 ---------------- */

static inline uint64_t expect_word(uint32_t slot, uint64_t byte_off)
{
	return ((uint64_t)(slot + 1) << TAG_SHIFT) | (byte_off / 8);
}

static void fill_src(struct ctx *c, const struct opts *o)
{
	for (uint32_t k = 0; k < o->slots; k++) {
		uint64_t *p = (uint64_t *)((char *)c->src + (uint64_t)k * o->size);

		for (uint64_t w = 0; w < o->size / 8; w++)
			p[w] = expect_word(k, w * 8);
	}
	c->flag_src = (uint64_t *)((char *)c->src + (uint64_t)o->slots * o->size);
	memset(c->flag_src, 0, FLAG_BYTES);
}

/* ---------------- hbm_peek 窗口 ---------------- */

/*
 * 从 dmesg 里认本次 mcMalloc 的 HBM 物理地址。
 * udma 在 pin 成功时打印：
 *   [GPU-TRACE] pin OK provider=metax gpu_va=0x.. mapped=0x.. ... nents=1 first_pa=0x..
 * 取 gpu_va 命中、nents=1、mapped 够大的最后一条。
 */
static uint64_t pa_from_dmesg(const struct ctx *c)
{
	char line[1024];
	uint64_t found = 0;
	FILE *f = popen("dmesg 2>/dev/null", "r");

	if (!f) {
		fprintf(stderr, "[pa  ] 无法执行 dmesg\n");
		return 0;
	}
	while (fgets(line, sizeof(line), f)) {
		uint64_t gpu_va = 0, mapped = 0, first_pa = 0;
		unsigned nents = 0;
		const char *p = strstr(line, "[GPU-TRACE] pin OK");
		const char *q;

		if (!p)
			continue;
		if (!(q = strstr(p, "gpu_va=")) || sscanf(q, "gpu_va=0x%" SCNx64, &gpu_va) != 1)
			continue;
		if (!(q = strstr(p, "mapped=")) || sscanf(q, "mapped=0x%" SCNx64, &mapped) != 1)
			continue;
		if (!(q = strstr(p, "nents=")) || sscanf(q, "nents=%u", &nents) != 1)
			continue;
		if (!(q = strstr(p, "first_pa=")) ||
		    sscanf(q, "first_pa=0x%" SCNx64, &first_pa) != 1)
			continue;
		if (gpu_va != (uint64_t)(uintptr_t)c->hbm || mapped < c->hbm_bytes)
			continue;
		if (nents != 1) {
			fprintf(stderr, "[pa  ] 匹配到 gpu_va=0x%" PRIx64 " 但 nents=%u，"
				"HBM 物理不连续，无法用本测试\n", gpu_va, nents);
			found = 0;
			continue;
		}
		found = first_pa;
	}
	pclose(f);
	if (found)
		DBG("[pa  ] 自动识别：gpu_va=%p -> PA 0x%" PRIx64 "（来自 dmesg GPU-TRACE）\n",
		       c->hbm, found);
	return found;
}

/* 把 HBM 缓冲区 [off, off+len) 经 hbm_peek 映射给 CPU（Device-nGnRE）。 */
static int open_window(struct ctx *c, const struct opts *o, uint64_t off, uint64_t len,
		       int writable)
{
	struct hbm_peek_win w;
	uint64_t base = o->base_pa;

	if (!base)
		base = pa_from_dmesg(c);
	if (!base && !isatty(STDIN_FILENO)) {
		fprintf(stderr, "[pa  ] 自动识别 HBM PA 失败，且不是交互终端：用 -p 指定\n");
		return -1;
	}
	if (!base) {
		printf("\n自动识别失败。手工查：\n"
		       "  dmesg | grep 'GPU-TRACE] pin OK' | tail -1\n"
		       "  缓冲区起始 PA = first_pa + (%p - gpu_va)    （nents 必须为 1）\n"
		       "输入缓冲区起始 PA（0x...）：",
		       c->hbm);
		fflush(stdout);
		if (scanf("%" SCNx64, &base) != 1 || !base) {
			fprintf(stderr, "invalid PA\n");
			return -1;
		}
	}
	c->hbm_pa = base;

	c->peek_fd = open(HBM_PEEK_DEV, O_RDWR);
	if (c->peek_fd < 0) {
		fprintf(stderr, "open %s: %s（先 insmod hbm_peek.ko，并用 root 运行）\n",
			HBM_PEEK_DEV, strerror(errno));
		return -1;
	}
	w.pa = base + off;
	w.size = len;
	if (ioctl(c->peek_fd, HBM_PEEK_SET, &w) != 0) {
		fprintf(stderr, "HBM_PEEK_SET pa=0x%" PRIx64 ": %s\n", (uint64_t)w.pa, strerror(errno));
		return -1;
	}
	c->win = mmap(NULL, len, PROT_READ | (writable ? PROT_WRITE : 0), MAP_SHARED,
		      c->peek_fd, 0);
	if (c->win == MAP_FAILED) {
		c->win = NULL;
		fprintf(stderr, "mmap hbm_peek: %s\n", strerror(errno));
		return -1;
	}
	c->win_len = len;
	c->win_hbm_off = off;
	DBG("[win ] HBM 缓冲区偏移 0x%" PRIx64 " 起 0x%" PRIx64 " 字节 -> PA 0x%" PRIx64
	       " -> CPU uva %p（Device-nGnRE%s）\n",
	       off, len, (uint64_t)w.pa, (void *)c->win, writable ? "，可写" : "");
	return 0;
}

static uint64_t kread(struct ctx *c, uint64_t off)
{
	struct hbm_peek_rd r = { .off = off, .val = 0 };

	if (ioctl(c->peek_fd, HBM_PEEK_READ, &r) != 0)
		return ~0ULL;
	return r.val;
}

/* 辅助区必须从 0 开始：门铃/flag 等的是 i+1，CQ 的 owner 位第一圈等的是 1。 */
static int zero_aux(struct ctx *c)
{
	void *aux = (char *)c->hbm + c->aux_off;

	if (mc_memset && mc_dev_sync) {
		if (mc_memset(aux, 0, AUX_BYTES) != 0 || mc_dev_sync() != 0) {
			fprintf(stderr, "mcMemset(aux) failed\n");
			return -1;
		}
		return 0;
	}
	if (c->aux_bar) {
		for (uint64_t k = 0; k < AUX_BYTES / 8; k++)
			c->aux_bar[k] = 0;
		wmb_dev();
		return 0;
	}
	fprintf(stderr, "缺少 mcMemset/mcDeviceSynchronize，且辅助区没有 CPU 映射，无法清零\n");
	return -1;
}

/* ---------------- URMA 建立（一次性） ---------------- */

static urma_target_seg_t *reg_seg(struct ctx *c, const char *what, void *va, uint64_t len,
				  int gpu, urma_token_id_t *tid)
{
	urma_seg_cfg_t cfg;
	urma_target_seg_t *s;

	memset(&cfg, 0, sizeof(cfg));
	cfg.va = (uint64_t)(uintptr_t)va;
	cfg.len = len;
	cfg.flag.bs.token_policy = URMA_TOKEN_NONE;
	cfg.flag.bs.cacheable = URMA_NON_CACHEABLE;
	cfg.flag.bs.access = URMA_ACCESS_READ | URMA_ACCESS_WRITE;
	if (tid) {
		cfg.token_id = tid;
		cfg.flag.bs.token_id_valid = URMA_TOKEN_ID_VALID;
	}
	cfg.is_gpu_seg = gpu ? 1 : 0;

	errno = 0;
	s = urma_register_seg(c->uctx, &cfg);
	if (!s) {
		fprintf(stderr, "register_seg(%s) failed: va=%p len=0x%" PRIx64
			" is_gpu_seg=%u errno=%d (%s)\n",
			what, va, len, cfg.is_gpu_seg, errno, strerror(errno));
		if (gpu)
			fprintf(stderr,
				"  GPU seg 失败请按顺序检查：\n"
				"    dmesg | tail -40                         # udma 的具体报错\n"
				"    lsmod | grep -E 'udma|metax'             # 需要 udma_metax_p2p_bridge\n"
				"    cat /sys/module/udma/parameters/gpu_vendor   # 应为 metax 或 auto\n"
				"    strings $I/lib/liburma.so | grep -c is_gpu_seg  # 0 = liburma 版本过旧\n");
	}
	return s;
}

static urma_target_seg_t *import_self(struct ctx *c, urma_target_seg_t *s)
{
	urma_token_t token;
	urma_import_seg_flag_t f;

	memset(&token, 0, sizeof(token));
	memset(&f, 0, sizeof(f));
	f.bs.mapping = URMA_SEG_MAPPED;
	f.bs.access = URMA_ACCESS_READ | URMA_ACCESS_WRITE;
	return urma_import_seg(c->uctx, &s->seg, &token, 0, f);
}

static uint64_t tseg_base(const urma_target_seg_t *t)
{
	return t->mva ? t->mva : t->seg.ubva.va;
}

/* udma 在 probe 时打印 "ucp_jfc start_idx = A, max_cnt = B"，取最后一条。 */
static void ucp_jfc_range(uint32_t *start, uint32_t *cnt)
{
	char line[512];
	FILE *f = popen("dmesg 2>/dev/null", "r");

	*start = 0;
	*cnt = 0;
	if (!f)
		return;
	while (fgets(line, sizeof(line), f)) {
		const char *p = strstr(line, "ucp_jfc start_idx = ");
		unsigned a, b;

		if (p && sscanf(p, "ucp_jfc start_idx = %u, max_cnt = %u", &a, &b) == 2) {
			*start = a;
			*cnt = b;
		}
	}
	pclose(f);
}

/*
 * gpu-cq-hbm 的 JFC：先 alloc 不激活，把 ID 设到 STARS/CCU/UCP 号段，
 * 再把 CQE 基地址指到 HBM 辅助区，最后激活。驱动只对这三类 JFC 开放自定义
 * CQE 基地址：UCP 直接把传入值当作 DMA 地址，STARS/CCU 要求是 VM_PFNMAP 的
 * VA 并自己查页表换成物理地址（hbm_peek 的 mmap 正好是）。
 */
static int create_hbm_jfc(struct ctx *c, const struct opts *o)
{
	urma_jfc_cfg_t cfg;
	uint32_t ucp_start, ucp_cnt, id;
	uint64_t base, pa;
	void *va = (char *)c->win + AUX_CQ_OFF;

	ucp_jfc_range(&ucp_start, &ucp_cnt);
	if (o->jfc_id >= 0) {
		id = (uint32_t)o->jfc_id;
	} else if (ucp_cnt) {
		id = ucp_start;
	} else {
		fprintf(stderr,
			"[jfc ] dmesg 里没有 UCP JFC 号段（ucp_jfc start_idx = ..），请用 -J 指定\n"
			"       STARS/CCU 类型的 JFC ID（固件分配的号段，驱动不打印）\n");
		return -1;
	}
	c->jfc_ucp = ucp_cnt && id >= ucp_start && id < ucp_start + ucp_cnt;
	pa = c->hbm_pa + c->aux_off + AUX_CQ_OFF;
	base = c->jfc_ucp ? pa : (uint64_t)(uintptr_t)va;

	memset(&cfg, 0, sizeof(cfg));
	cfg.depth = JFC_DEPTH;
	if (urma_alloc_jfc(c->uctx, &cfg, &c->jfc) != URMA_SUCCESS || !c->jfc) {
		fprintf(stderr, "[jfc ] urma_alloc_jfc failed\n");
		c->jfc = NULL;
		return -1;
	}
	if (urma_set_jfc_opt(c->jfc, URMA_JFC_ID, &id, sizeof(id)) != URMA_SUCCESS) {
		fprintf(stderr, "[jfc ] set JFC_ID=%u failed（不在任何号段或已被占用，看 dmesg）\n",
			id);
		return -1;
	}
	if (urma_set_jfc_opt(c->jfc, URMA_JFC_CQE_BASE_ADDR, &base, sizeof(base)) !=
	    URMA_SUCCESS) {
		fprintf(stderr, "[jfc ] set CQE_BASE_ADDR=0x%" PRIx64 " failed（ID %u 不是 "
			"STARS/CCU/UCP 类型，或 VA 不是 PFN 映射，看 dmesg）\n", base, id);
		return -1;
	}
	if (urma_active_jfc(c->jfc) != URMA_SUCCESS) {
		fprintf(stderr, "[jfc ] urma_active_jfc failed（看 dmesg）\n");
		return -1;
	}
	DBG("[jfc ] id=%u type=%s CQ 在 HBM：PA 0x%" PRIx64 " / CPU uva %p / 传给驱动 0x%"
	       PRIx64 "\n", id, c->jfc_ucp ? "UCP" : "STARS/CCU", pa, va, base);
	return 0;
}

static int setup_jetty(struct ctx *c, const struct opts *o)
{
	urma_jfc_cfg_t jfc_cfg;
	urma_jfr_cfg_t jfr_cfg;
	urma_jetty_cfg_t jcfg;
	urma_rjetty_t rj;
	urma_token_t token;

	if (o->mode == M_GPU_CQ_HBM) {
		if (create_hbm_jfc(c, o) != 0)
			return -1;
	} else {
		memset(&jfc_cfg, 0, sizeof(jfc_cfg));
		jfc_cfg.depth = JFC_DEPTH;
		c->jfc = urma_create_jfc(c->uctx, &jfc_cfg);
		if (!c->jfc)
			return -1;
	}

	memset(&jfr_cfg, 0, sizeof(jfr_cfg));
	jfr_cfg.depth = 16;
	jfr_cfg.trans_mode = URMA_TM_RC;
	jfr_cfg.max_sge = 1;
	jfr_cfg.jfc = c->jfc;
	c->jfr = urma_create_jfr(c->uctx, &jfr_cfg);
	if (!c->jfr)
		return -1;

	memset(&jcfg, 0, sizeof(jcfg));
	jcfg.flag.bs.share_jfr = 1;
	jcfg.jfs_cfg.depth = SQ_DEPTH;
	jcfg.jfs_cfg.trans_mode = URMA_TM_RC;
	jcfg.jfs_cfg.max_sge = 1;
	jcfg.jfs_cfg.max_rsge = 1;
	jcfg.jfs_cfg.rnr_retry = URMA_TYPICAL_RNR_RETRY;
	jcfg.jfs_cfg.err_timeout = URMA_TYPICAL_ERR_TIMEOUT;
	jcfg.jfs_cfg.jfc = c->jfc;
	jcfg.shared.jfr = c->jfr;
	jcfg.shared.jfc = c->jfc;
	c->jetty = urma_create_jetty(c->uctx, &jcfg);
	if (!c->jetty)
		return -1;

	memset(&rj, 0, sizeof(rj));
	memset(&token, 0, sizeof(token));
	rj.jetty_id = c->jetty->jetty_id;
	rj.trans_mode = URMA_TM_RC;
	rj.type = URMA_JETTY;
	c->tjetty = urma_import_jetty(c->uctx, &rj, &token);
	if (!c->tjetty || urma_bind_jetty(c->jetty, c->tjetty) != URMA_SUCCESS)
		return -1;
	DBG("[urma] jetty id=%u loopback bound\n", c->jetty->jetty_id.id);
	return 0;
}

static int setup(struct ctx *c, const struct opts *o)
{
	const struct mode_info *mi = &modes[o->mode];
	urma_device_t *dev;
	uint64_t src_bytes = (uint64_t)o->slots * o->size + FLAG_BYTES;

	if (urma_init(NULL) != URMA_SUCCESS)
		return -1;
	dev = urma_get_device_by_name((char *)o->dev);
	if (!dev) {
		fprintf(stderr, "no device %s\n", o->dev);
		return -1;
	}
	c->uctx = urma_create_context(dev, o->eid);
	if (!c->uctx) {
		fprintf(stderr, "urma_create_context failed\n");
		return -1;
	}

	c->src = aligned_alloc(PG, src_bytes);
	if (!c->src)
		return -1;
	fill_src(c, o);

	c->aux_off = (uint64_t)o->qdepth * o->size;
	c->hbm_bytes = c->aux_off + AUX_BYTES;
	if (mc_set_device(o->gpu) != 0 || mc_malloc(&c->hbm, c->hbm_bytes) != 0 || !c->hbm) {
		fprintf(stderr, "mcSetDevice/mcMalloc(%" PRIu64 ") failed\n", c->hbm_bytes);
		return -1;
	}

	c->hbm_tid = urma_alloc_token_id(c->uctx);
	if (!c->hbm_tid) {
		fprintf(stderr, "urma_alloc_token_id failed\n");
		return -1;
	}
	c->src_seg = reg_seg(c, "src/DDR", c->src, src_bytes, 0, NULL);
	c->hbm_seg = reg_seg(c, "hbm/GPU", c->hbm, c->hbm_bytes, 1, c->hbm_tid);
	if (!c->src_seg || !c->hbm_seg)
		return -1;
	c->hbm_tseg = import_self(c, c->hbm_seg);
	if (!c->hbm_tseg) {
		fprintf(stderr, "import_seg failed\n");
		return -1;
	}
	DBG("[mem ] src  DDR  va=%p  size=%u x 0x%" PRIx64 " + flag 0x%lx\n", c->src,
	       o->slots, o->size, FLAG_BYTES);
	DBG("[mem ] HBM  GPU  va=%p  size=%u x 0x%" PRIx64 " + aux 0x%lx（aux 偏移 0x%"
	       PRIx64 "）\n", c->hbm, o->qdepth, o->size, AUX_BYTES, c->aux_off);

	if (mi->win == WIN_TAIL && open_window(c, o, o->size - o->win, o->win, 0) != 0)
		return -1;
	if (mi->win == WIN_AUX) {
		if (open_window(c, o, c->aux_off, AUX_BYTES, 1) != 0)
			return -1;
		c->aux_bar = c->win;
	}
	if (mi->wait == WAIT_HBM || o->mode == M_GPU_CQ_HBM) {
		if (zero_aux(c) != 0)
			return -1;
	}

	if (setup_jetty(c, o) != 0) {
		fprintf(stderr, "urma jfc/jetty setup failed\n");
		return -1;
	}
	return 0;
}

/* ---------------- 数据面 ---------------- */

static void make_wr(urma_jfs_wr_t *wr, urma_sge_t *s, urma_sge_t *d, urma_target_jetty_t *tj,
		    uint64_t src, urma_target_seg_t *sseg, uint64_t dst,
		    urma_target_seg_t *dseg, uint32_t len, int order, int comp, uint64_t uctx)
{
	memset(wr, 0, sizeof(*wr));
	memset(s, 0, sizeof(*s));
	memset(d, 0, sizeof(*d));
	s->addr = src;
	s->len = len;
	s->tseg = sseg;
	d->addr = dst;
	d->len = len;
	d->tseg = dseg;
	wr->opcode = URMA_OPC_WRITE;
	wr->flag.bs.place_order = order;
	wr->flag.bs.complete_enable = comp;
	wr->tjetty = tj;
	wr->user_ctx = uctx;
	wr->rw.src.sge = s;
	wr->rw.src.num_sge = 1;
	wr->rw.dst.sge = d;
	wr->rw.dst.num_sge = 1;
}

/* 下发第 i 轮的数据 WRITE，目的是 HBM 的第 region 个区域，带 CQE。 */
static int post_iter(struct ctx *c, const struct opts *o, uint64_t i, uint32_t slot,
		     uint32_t region)
{
	urma_jfs_wr_t data, *bad = NULL;
	urma_sge_t ds, dd;
	uint64_t src = (uint64_t)(uintptr_t)c->src + (uint64_t)slot * o->size;
	uint64_t dst = tseg_base(c->hbm_tseg) + (uint64_t)region * o->size;

	make_wr(&data, &ds, &dd, c->tjetty, src, c->src_seg, dst, c->hbm_tseg,
		(uint32_t)o->size, o->order, 1, i);
	return urma_post_jetty_send_wr(c->jetty, &data, &bad);
}

/*
 * gpu-flag：数据 WR（不要 CQE）后面紧跟一个 8 字节的 flag WR，把 i+1 写进
 * HBM 辅助区第 region 个字，只有 flag WR 带 CQE。两个 WR 一次提交。
 */
static int post_flag_iter(struct ctx *c, const struct opts *o, uint64_t i, uint32_t slot,
			  uint32_t region)
{
	urma_jfs_wr_t data, flag, *bad = NULL;
	urma_sge_t ds, dd, fs, fd;
	uint64_t *fsrc = &c->flag_src[i % FLAG_SLOTS];
	uint64_t src = (uint64_t)(uintptr_t)c->src + (uint64_t)slot * o->size;
	uint64_t base = tseg_base(c->hbm_tseg);

	*fsrc = i + 1;
	make_wr(&data, &ds, &dd, c->tjetty, src, c->src_seg, base + (uint64_t)region * o->size,
		c->hbm_tseg, (uint32_t)o->size, o->order, 0, i);
	make_wr(&flag, &fs, &fd, c->tjetty, (uint64_t)(uintptr_t)fsrc, c->src_seg,
		base + c->aux_off + (uint64_t)region * 8, c->hbm_tseg, 8, o->flag_order, 1, i);
	data.next = &flag;
	return urma_post_jetty_send_wr(c->jetty, &data, &bad);
}

static int post_round(struct ctx *c, const struct opts *o, uint64_t i)
{
	uint32_t slot = (uint32_t)(i % o->slots);
	uint32_t region = (uint32_t)(i % o->qdepth);
	int ret;

	c->tpost[i % MAX_QDEPTH] = ticks();
	ret = o->mode == M_GPU_FLAG ? post_flag_iter(c, o, i, slot, region)
				    : post_iter(c, o, i, slot, region);
	if (ret != 0)
		fprintf(stderr, "post iter=%" PRIu64 " failed\n", i);
	return ret;
}

/* 等一个 CQE，并确认它属于第 want 个 WR：RC 下 CQE 必须按提交顺序回来。 */
static int wait_cqe(struct ctx *c, struct stats *st, uint64_t want)
{
	urma_cr_t cr;
	uint64_t t0 = ticks();

	for (;;) {
		int n = urma_poll_jfc(c->jfc, 1, &cr);

		if (n > 0) {
			if (cr.status != URMA_CR_SUCCESS) {
				fprintf(stderr, "CQE status=%d user_ctx=%" PRIu64 "\n", cr.status,
					cr.user_ctx);
				return -1;
			}
			if (st && cr.user_ctx != want) {
				st->cqe_ooo++;
				if (st->detail++ < detail_cap())
					printf("  [cqe-ooo] want WR %" PRIu64 " got WR %" PRIu64 "\n",
					       want, cr.user_ctx);
			}
			return 0;
		}
		if (n < 0 || t2ns(ticks() - t0) > WAIT_TIMEOUT_NS) {
			fprintf(stderr, "poll_jfc %s\n", n < 0 ? "error" : "timeout");
			return -1;
		}
	}
}

/* ---------------- gpu-cq-*：host 侧直接看 CQ ---------------- */

static inline uint32_t cqe_dw(const struct ctx *c, uint32_t n, uint32_t stride, int dw)
{
	const volatile uint32_t *e =
	    (const volatile uint32_t *)(c->cq_host + (uint64_t)(n & (c->cq_cnt - 1)) * stride);

	return e[dw];
}

static inline int cqe_valid(uint32_t dw0, uint32_t n, uint32_t cnt)
{
	return ((dw0 >> CQE_OWNER_SHIFT) & 1u) != ((n / cnt) & 1u);
}

/* 等第 n 项 CQE 生效；stride 未知时只能看第 0 项。 */
static int cq_wait_entry(struct ctx *c, uint32_t n, uint32_t stride)
{
	uint64_t t0 = ticks();

	while (!cqe_valid(cqe_dw(c, n, stride, 0), n, c->cq_cnt)) {
		if (t2ns(ticks() - t0) > WAIT_TIMEOUT_NS) {
			fprintf(stderr, "[cq  ] CQ[%u] 2s 内没有生效（dw0=0x%08x）\n", n,
				cqe_dw(c, n, stride, 0));
			return -1;
		}
	}
	rmb_ld();
	return 0;
}

static void cq_advance(struct ctx *c)
{
	c->cq_n++;
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	*c->cq_db = c->cq_n & JFC_CI_MASK;
}

/*
 * CQE 大小与 WR 的认法：发两个 WR，第 0 项必在偏移 0。send CQE 的 user_data
 * 是 provider 的 SQ 队列指针（两项相同），entry_idx 是 WQE 在 SQ 里的位置。
 * 在候选偏移里找 user_data 相同、entry_idx 不同的那一项，两者之差就是每个
 * WR 占的 SQ 位置数。两项都由 host 消费掉，GPU 从第 2 项开始。
 */
static int cq_calibrate(struct ctx *c, const struct opts *o)
{
	static const uint32_t cand[] = { 32, 64, 128, 256 };
	uint32_t dw0, e1 = 0;
	uint64_t t0;

	if (post_iter(c, o, CAL_UCTX_A, o->slots - 1, 0) != 0 || cq_wait_entry(c, 0, 64) != 0)
		return -1;
	dw0 = cqe_dw(c, 0, 64, 0);
	if (dw0 >> CQE_STATUS_SHIFT) {
		fprintf(stderr, "[cq  ] CQ[0] status=%u，校准 WR 失败\n", dw0 >> CQE_STATUS_SHIFT);
		return -1;
	}
	c->cq_e0 = cqe_dw(c, 0, 64, CQE_IDX_DW) & CQE_IDX_MASK;
	c->cq_udl = cqe_dw(c, 0, 64, CQE_UDL_DW);
	if (post_iter(c, o, CAL_UCTX_B, o->slots - 1, 0) != 0)
		return -1;
	t0 = ticks();
	while (!c->cq_stride) {
		for (unsigned k = 0; k < sizeof(cand) / sizeof(cand[0]); k++) {
			if (cqe_valid(cqe_dw(c, 1, cand[k], 0), 1, c->cq_cnt) &&
			    cqe_dw(c, 1, cand[k], CQE_UDL_DW) == c->cq_udl &&
			    (cqe_dw(c, 1, cand[k], CQE_IDX_DW) & CQE_IDX_MASK) != c->cq_e0) {
				c->cq_stride = cand[k];
				e1 = cqe_dw(c, 1, cand[k], CQE_IDX_DW) & CQE_IDX_MASK;
				break;
			}
		}
		if (t2ns(ticks() - t0) > WAIT_TIMEOUT_NS) {
			fprintf(stderr, "[cq  ] 第二个校准 CQE 在任何候选偏移都找不到"
				"（CQ[0] dw0=0x%08x dw1=0x%08x dw5=0x%08x）\n", dw0,
				cqe_dw(c, 0, 64, CQE_IDX_DW), c->cq_udl);
			return -1;
		}
	}
	c->cq_d = (e1 - c->cq_e0) & CQE_IDX_MASK;
	/* SQ 至少有 SQ_DEPTH*d 个位置且是 2 的幂，entry_idx 按它或 16 位回绕 */
	if (c->cq_d && !(c->cq_d & (c->cq_d - 1)))
		c->cq_emask = ((uint64_t)SQ_DEPTH * c->cq_d >= 0x10000) ? CQE_IDX_MASK
								    : SQ_DEPTH * c->cq_d - 1;
	else
		fprintf(stderr, "[cq  ] 每个 WR 占 %u 个 SQ 位置，不是 2 的幂，不核对 entry_idx\n",
			c->cq_d);
	c->cq_n = 0;
	cq_advance(c);
	cq_advance(c);
	DBG("[cq  ] CQE 大小 %u 字节，%u 项；entry_idx 起点 %u 步长 %u 掩码 0x%x；GPU 从第 %u 项开始看\n",
	    c->cq_stride, c->cq_cnt, c->cq_e0, c->cq_d, c->cq_emask, c->cq_n);
	return 0;
}

/* 第 n 项 CQE 是不是第 n-2 个测试 WR、且成功 */
static int cqe_ok(const struct ctx *c, uint32_t n, uint32_t dw0, uint32_t dw1)
{
	if (dw0 >> CQE_STATUS_SHIFT)
		return 0;
	if (!c->cq_emask)
		return 1;
	return ((dw1 - c->cq_e0 - n * c->cq_d) & c->cq_emask) == 0;
}

static int setup_cq(struct ctx *c, const struct opts *o)
{
	uint64_t va = 0, db = 0;
	uint32_t depth = 0, expect = JFC_DEPTH;

	if (urma_get_jfc_opt(c->jfc, URMA_JFC_DB_ADDR, &db, sizeof(db)) != URMA_SUCCESS || !db) {
		fprintf(stderr, "[cq  ] get JFC_DB_ADDR failed\n");
		return -1;
	}
	c->cq_db = (volatile uint32_t *)(uintptr_t)db;

	if (o->mode == M_GPU_CQ_DRAM) {
		if (urma_get_jfc_opt(c->jfc, URMA_JFC_CQE_BASE_ADDR, &va, sizeof(va)) !=
			URMA_SUCCESS || !va) {
			fprintf(stderr, "[cq  ] get JFC_CQE_BASE_ADDR failed\n");
			return -1;
		}
		c->cq_host = (volatile uint8_t *)(uintptr_t)va;
	} else {
		c->cq_host = (volatile uint8_t *)c->win + AUX_CQ_OFF;
		c->cq_gpu = (uint64_t)(uintptr_t)c->hbm + c->aux_off + AUX_CQ_OFF;
	}

	if (urma_get_jfc_opt(c->jfc, URMA_JFC_DEPTH, &depth, sizeof(depth)) == URMA_SUCCESS &&
	    depth && !(depth & (depth - 1))) {
		if (depth != expect)
			DBG("[cq  ] 驱动报告 CQ 深度 %u（申请 %u），按驱动的来\n", depth, expect);
		c->cq_cnt = depth;
	} else {
		DBG("[cq  ] 读不到 CQ 深度，按申请的 %u 算\n", expect);
		c->cq_cnt = expect;
	}

	if (cq_calibrate(c, o) != 0)
		return -1;
	if ((uint64_t)c->cq_cnt * c->cq_stride > AUX_BYTES - AUX_CQ_OFF &&
	    o->mode == M_GPU_CQ_HBM) {
		fprintf(stderr, "[cq  ] CQ %u x %u 超出 HBM 辅助区\n", c->cq_cnt, c->cq_stride);
		return -1;
	}

	if (o->mode == M_GPU_CQ_DRAM) {
		size_t len = ((size_t)c->cq_cnt * c->cq_stride + PG - 1) & ~(PG - 1);
		void *d = NULL;
		void *h = (void *)(uintptr_t)va;

		/*
		 * 这块是驱动 mmap 给用户态的内核内存（VM_PFNMAP|VM_IO），普通注册会被拒。
		 * 标志位同 HIP：1 Portable，2 Mapped，4 IoMemory，8 ReadOnly。
		 */
		static const unsigned int flags[] = { 0x02, 0x06, 0x04, 0x0a, 0x0e, 0x00, 0x03 };
		int rc[sizeof(flags) / sizeof(flags[0])];
		unsigned k;

		for (k = 0; k < sizeof(flags) / sizeof(flags[0]); k++) {
			rc[k] = mc_host_register(h, len, flags[k]);
			if (rc[k] == 0)
				break;
		}
		if (k == sizeof(flags) / sizeof(flags[0])) {
			fprintf(stderr, "[cq  ] mcHostRegister(CQ %p, 0x%zx) 每种标志都失败（", h, len);
			for (k = 0; k < sizeof(flags) / sizeof(flags[0]); k++)
				fprintf(stderr, "%s0x%x->%d", k ? " " : "", flags[k], rc[k]);
			fprintf(stderr, "）：MACA 不接受驱动的 CQ 映射，gpu-cq-dram 做不了\n");
			return -1;
		}
		DBG("[cq  ] mcHostRegister(CQ) 用标志 0x%x 成功\n", flags[k]);
		c->cq_reg = h;
		if (mc_get_device_ptr(&d, h, 0) != 0 || !d) {
			fprintf(stderr, "[cq  ] mcHostGetDevicePointer(CQ) failed\n");
			return -1;
		}
		c->cq_gpu = (uint64_t)(uintptr_t)d;
	}
	DBG("[cq  ] CQ host=%p gpu=0x%" PRIx64 " sw_db=%p\n", (void *)c->cq_host, c->cq_gpu,
	       (void *)c->cq_db);
	return 0;
}

/* GPU 已经判过第 i 轮；host 再核对一遍这项 CQE 并推进 CI。 */
static int cq_consume(struct ctx *c, struct stats *st, uint64_t i)
{
	uint32_t n = c->cq_n, dw0, dw1;

	if (cq_wait_entry(c, n, c->cq_stride) != 0)
		return -1;
	dw0 = cqe_dw(c, n, c->cq_stride, 0);
	dw1 = cqe_dw(c, n, c->cq_stride, CQE_IDX_DW);
	if (!cqe_ok(c, n, dw0, dw1) || cqe_dw(c, n, c->cq_stride, CQE_UDL_DW) != c->cq_udl) {
		st->cqe_ooo++;
		if (st->detail++ < detail_cap())
			printf("  [cqe-bad] host: CQ[%u] status=%u entry_idx=%u want %u (WR %" PRIu64
			       ")\n", n, dw0 >> CQE_STATUS_SHIFT, dw1 & CQE_IDX_MASK,
			       (c->cq_e0 + n * c->cq_d) & CQE_IDX_MASK, i);
	}
	cq_advance(c);
	return 0;
}

/* ---------------- GPU 校验算子 ---------------- */

/* 轮询的字在 HBM 里才用 -P；host 内存（DRAM 门铃、DRAM CQ）只能 volatile 读 */
static int polls_hbm(enum mode m)
{
	return modes[m].wait == WAIT_HBM || m == M_GPU_CQ_HBM;
}

static int gpu_poll_kind(const struct opts *o)
{
	if (!polls_hbm(o->mode))
		return POLL_VOLATILE;
	return o->poll < 0 ? POLL_FENCE : o->poll;
}

/* GPU 算子的控制块：pinned host 内存，host 写门铃/STOP、算子回执。 */
static int setup_gpu_checker(struct ctx *c, const struct opts *o)
{
	const struct mode_info *mi = &modes[o->mode];
	struct checker_args a;

	c->ctrl = aligned_alloc(PG, CTRL_BYTES);
	if (!c->ctrl)
		return -1;
	memset((void *)c->ctrl, 0, CTRL_BYTES);

	if (mc_host_register((void *)c->ctrl, CTRL_BYTES, MC_HOST_REGISTER_MAPPED) != 0) {
		fprintf(stderr, "mcHostRegister(ctrl) failed\n");
		return -1;
	}
	if (mc_get_device_ptr(&c->dctrl, (void *)c->ctrl, 0) != 0 || !c->dctrl) {
		fprintf(stderr, "mcHostGetDevicePointer(ctrl) failed\n");
		return -1;
	}

	memset(&a, 0, sizeof(a));
	a.ctrl = (uint64_t)(uintptr_t)c->dctrl;
	a.hbm = (uint64_t)(uintptr_t)c->hbm;
	a.words = (uint64_t)(uintptr_t)c->hbm + c->aux_off;
	a.cq = c->cq_gpu;
	a.region_words = o->size / 8;
	a.win_word0 = (o->size - o->win) / 8;
	a.nwords = (unsigned int)(o->win / 8);
	a.slots = o->slots;
	a.qdepth = o->qdepth;
	a.wait = (unsigned int)mi->wait;
	a.cq_stride = c->cq_stride;
	a.cq_cnt = c->cq_cnt;
	a.cq_n0 = c->cq_n;
	a.poll = (unsigned int)gpu_poll_kind(o);
	if (gpu_checker_start(&a) != 0)
		return -1;
	{
		uint64_t t0 = ticks();
		uint32_t echo;

		while ((echo = __atomic_load_n(&c->ctrl[CTRL_ECHO], __ATOMIC_ACQUIRE)) == 0 &&
		       t2ns(ticks() - t0) < WAIT_TIMEOUT_NS)
			;
		if (echo != (CHECKER_ABI | a.poll)) {
			fprintf(stderr, "[gpu ] 算子回报 0x%08x，期望 0x%08x：链接的 gpu_checker.o 不是"
				"这版源码编出来的，./build.sh -c 后重编\n", echo, CHECKER_ABI | a.poll);
			return -1;
		}
	}

	DBG("[gpu ] 常驻校验算子已启动：%u blocks x %u threads，ctrl=%p dctrl=%p\n"
	       "[gpu ] 每轮校验 %u 个 8B 字（区域内偏移 0x%" PRIx64 " 起%s），Q=%u 个区域\n",
	       CHECK_BLOCKS, CHECK_THREADS, (void *)c->ctrl, c->dctrl, a.nwords,
	       o->size - o->win, o->win == o->size ? "，即整个区域" : "", o->qdepth);
	return 0;
}

static void stop_gpu_checker(struct ctx *c)
{
	if (!c->ctrl)
		return;
	c->ctrl[CTRL_CMD] = CTRL_STOP;
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	if (c->cmo)
		cmo_line(&c->ctrl[CTRL_CMD]);
	(void)gpu_checker_join();
	if (mc_host_unregister)
		(void)mc_host_unregister((void *)c->ctrl);
	free((void *)c->ctrl);
	c->ctrl = NULL;
}

static void record_seen(struct stats *st, uint64_t seen)
{
	static const uint64_t lim[NRD - 1] = { 1000, 2000, 5000, 20000, 100000 };
	int b;

	st->seen_sum += seen;
	if (!st->seen_min || seen < st->seen_min)
		st->seen_min = seen;
	if (seen > st->seen_max)
		st->seen_max = seen;
	for (b = 0; b < NRD - 1 && seen >= lim[b]; b++)
		;
	st->seen_bucket[b]++;
}

/*
 * 第 i 轮交给 GPU 算子：需要门铃的模式在这里敲，然后等 block 0 的 SEEN、
 * 再等齐所有 block 的回执。自己看信号的模式（CQE / flag）从发出 WR 起计时。
 */
static int gpu_round(struct ctx *c, const struct opts *o, struct stats *st, uint64_t i,
		     uint32_t slot, uint32_t region)
{
	const struct mode_info *mi = &modes[o->mode];
	uint32_t cmd = (uint32_t)(i + 1);
	uint32_t q = (uint32_t)(i % o->qdepth);
	volatile uint32_t *seen = c->ctrl + CTRL_SEEN_AT(q);
	uint64_t t0, lat, bad = 0;
	int first = -1;

	if (mi->db == DB_DRAM) {
		t0 = ticks();
		__atomic_store_n(&c->ctrl[CTRL_CMD], cmd, __ATOMIC_RELEASE);
		if (c->cmo)
			cmo_line(&c->ctrl[CTRL_CMD]);
	} else if (mi->db == DB_HBM) {
		t0 = ticks();
		c->aux_bar[region] = i + 1;
		wmb_dev();
	} else {
		t0 = c->tpost[i % MAX_QDEPTH];
	}

	for (;;) {
		if (c->cmo)
			cmo_line(seen);
		if (__atomic_load_n(&seen[SEEN_R], __ATOMIC_ACQUIRE) == cmd)
			break;
		if (t2ns(ticks() - t0) > WAIT_TIMEOUT_NS) {
			fprintf(stderr, "GPU checker never saw round %" PRIu64 " seen=%u%s\n", i,
				seen[SEEN_R],
				polls_hbm(o->mode) ? "（GPU 看不到 HBM 里的新值，换 -P 试）" : "");
			return -1;
		}
	}
	record_seen(st, t2ns(ticks() - t0));

	if (mi->wait == WAIT_CQE) {
		uint32_t dw0 = seen[SEEN_DW0], dw1 = seen[SEEN_DW1];
		uint32_t n = c->cq_n;

		if (!cqe_ok(c, n, dw0, dw1)) {
			st->cqe_ooo++;
			if (st->detail++ < detail_cap())
				printf("  [cqe-bad] gpu: CQ[%u] status=%u entry_idx=%u want %u (WR %"
				       PRIu64 ")\n", n, dw0 >> CQE_STATUS_SHIFT, dw1 & CQE_IDX_MASK,
				       (c->cq_e0 + n * c->cq_d) & CQE_IDX_MASK, i);
		}
	}

	for (int b = 0; b < CHECK_BLOCKS; b++) {
		volatile uint32_t *blk = c->ctrl + CTRL_BLK_AT(q, b);

		for (;;) {
			if (c->cmo)
				cmo_line(blk);
			if (__atomic_load_n(&blk[BLK_DONE], __ATOMIC_ACQUIRE) == cmd)
				break;
			if (t2ns(ticks() - t0) > WAIT_TIMEOUT_NS) {
				fprintf(stderr, "GPU checker timeout iter=%" PRIu64 " block=%d done=%u\n",
					i, b, blk[BLK_DONE]);
				return -1;
			}
		}
		if (blk[BLK_BAD]) {
			bad += blk[BLK_BAD];
			if (first < 0 || blk[BLK_OFF] < c->ctrl[CTRL_BLK_AT(q, first) + BLK_OFF])
				first = b;
		}
	}
	lat = t2ns(ticks() - t0);
	st->gpu_lat_sum += lat;
	if (lat > st->gpu_lat_max)
		st->gpu_lat_max = lat;
	st->gpu_rounds++;

	if (bad) {
		volatile uint32_t *blk = c->ctrl + CTRL_BLK_AT(q, first);
		uint64_t got = ((uint64_t)blk[BLK_HI] << 32) | blk[BLK_LO];

		st->gpu_bad_rounds++;
		st->gpu_bad_words += bad;
		if (st->detail++ < detail_cap())
			printf("  [gpu-stale] iter=%" PRIu64 " region=%u slot=%u bad_words=%" PRIu64
			       " first_off=0x%x got=0x%016" PRIx64 " (tag=%" PRIu64 " want_tag=%u)"
			       " lat=%" PRIu64 "ns\n", i, region, slot, bad, blk[BLK_OFF], got,
			       got >> TAG_SHIFT, slot + 1, lat);
	}
	return 0;
}

/* ---------------- cpu-read ---------------- */

static void record(struct stats *st, uint64_t i, uint64_t off, uint64_t want, uint64_t first,
		   uint32_t slots, uint64_t ns, int ok, uint64_t reads)
{
	static const uint64_t lim[NBUCKET - 1] = { 1000, 10000, 100000, 1000000, STALE_TIMEOUT_NS };
	char what[32];
	int b;

	st->stale++;
	if (!ok)
		st->never++;
	for (b = 0; b < NBUCKET - 1 && (!ok || ns >= lim[b]); b++)
		;
	st->bucket[b]++;
	if (ns > st->max_ns)
		st->max_ns = ns;

	if (st->detail++ >= detail_cap())
		return;
	if ((first & IDX_MASK) == (want & IDX_MASK) && (first >> TAG_SHIFT) >= 1 &&
	    (first >> TAG_SHIFT) <= slots)
		snprintf(what, sizeof(what), "lag=%" PRIu64,
			 ((want >> TAG_SHIFT) + slots - (first >> TAG_SHIFT)) % slots);
	else
		snprintf(what, sizeof(what), "garbage");
	printf("  [stale] iter=%" PRIu64 " off=0x%" PRIx64 " want=0x%016" PRIx64 " got=0x%016" PRIx64
	       " %s -> %s after %" PRIu64 "ns / %" PRIu64 " reads\n",
	       i, off, want, first, what, ok ? "OK" : "NEVER", ns, reads);
}

static void record_rd(struct stats *st, uint64_t ns)
{
	static const uint64_t lim[NRD - 1] = { 1000, 2000, 5000, 20000, 100000 };
	int b;

	st->rd_n++;
	st->rd_sum += ns;
	if (!st->rd_min || ns < st->rd_min)
		st->rd_min = ns;
	if (ns > st->rd_max)
		st->rd_max = ns;
	for (b = 0; b < NRD - 1 && ns >= lim[b]; b++)
		;
	st->rd_bucket[b]++;
}

/* first 已读过且不正确：继续读到正确或超时，记录旧值持续了多久。 */
static void resolve_word(struct ctx *c, const struct opts *o, struct stats *st, uint64_t i,
			 uint64_t woff, uint64_t want, uint64_t first)
{
	volatile uint64_t *p = c->win + woff / 8;
	uint64_t v, t0 = ticks(), reads = 1;

	do {
		v = *p;
		reads++;
	} while (v != want && t2ns(ticks() - t0) < STALE_TIMEOUT_NS);
	record(st, i, c->win_hbm_off + woff, want, first, o->slots, t2ns(ticks() - t0), v == want,
	       reads);
}

static void check_word(struct ctx *c, const struct opts *o, struct stats *st, uint64_t i,
		       uint32_t slot, uint64_t woff)
{
	uint64_t want = expect_word(slot, c->win_hbm_off + woff);
	uint64_t first = c->win[woff / 8];

	if (first != want)
		resolve_word(c, o, st, i, woff, want, first);
}

static void check_window(struct ctx *c, const struct opts *o, struct stats *st, uint64_t i,
			 uint32_t slot)
{
	uint64_t woff = o->win - 8;
	uint64_t want = expect_word(slot, c->win_hbm_off + woff);
	uint64_t t0, first;

	/* 尾部最晚落地，而且这是看到信号后的第一次读 —— 给它单独计时。 */
	rmb_ld();
	t0 = ticks();
	first = c->win[woff / 8];
	record_rd(st, t2ns(ticks() - t0));
	if (first != want)
		resolve_word(c, o, st, i, woff, want, first);

	for (uint64_t off = 0; off < o->win; off += PG)
		check_word(c, o, st, i, slot, off);
	st->checked++;
}

/* 校准：发一轮、等 CQE、睡 1ms，再读窗口首尾；对不上说明 PA 填错或不连续。 */
static int calibrate(struct ctx *c, const struct opts *o)
{
	uint32_t slot = o->slots - 1;
	uint64_t off[2] = { 0, o->win - 8 };

	if (post_iter(c, o, 0, slot, 0) != 0 || wait_cqe(c, NULL, 0) != 0)
		return -1;
	usleep(1000);
	for (int k = 0; k < 2; k++) {
		uint64_t want = expect_word(slot, c->win_hbm_off + off[k]);
		uint64_t u = c->win[off[k] / 8], kv = kread(c, off[k]);

		DBG("[cal ] off=0x%" PRIx64 " want=0x%016" PRIx64 " mmap=0x%016" PRIx64
		       " readq=0x%016" PRIx64 "\n", c->win_hbm_off + off[k], want, u, kv);
		if (u != want || kv != want) {
			fprintf(stderr, "[cal ] FAIL：窗口内容与 UDMA 写入不符 —— PA 填错或 HBM 不连续，停止\n");
			return -1;
		}
	}
	DBG("[cal ] PASS：窗口 PA 正确\n");

	/* 没有 UDMA 流量时的 BAR 读延迟，作为“数据已落地”的参照。 */
	{
		volatile uint64_t *tail = c->win + (o->win - 8) / 8;
		uint64_t min = ~0ULL, sum = 0;

		for (int k = 0; k < RD_BASE_SAMPLES; k++) {
			uint64_t t0 = ticks(), ns;

			(void)*tail;
			ns = t2ns(ticks() - t0);
			sum += ns;
			if (ns < min)
				min = ns;
		}
		c->rd_base_ns = min;
		DBG("[base] 空闲 BAR 读延迟 min=%" PRIu64 "ns avg=%" PRIu64 "ns（无 UDMA 流量）\n",
		       min, sum / RD_BASE_SAMPLES);
	}
	return 0;
}

/* ---------------- 主循环 ---------------- */

static const char *verdict_of(const struct opts *o, const struct stats *st)
{
	const struct mode_info *mi = &modes[o->mode];

	if (mi->neg)
		return st->gpu_bad_rounds ? "DETECTOR_OK" : "DETECTOR_BLIND";
	if (o->mode == M_CPU_READ)
		return st->stale || st->cqe_ooo ? "FAIL" : "PASS";
	return st->gpu_bad_rounds || st->cqe_ooo ? "FAIL" : "PASS";
}

static void print_gpu_result(const struct opts *o, const struct stats *st)
{
	const struct mode_info *mi = &modes[o->mode];
	const char *sig = mi->db == DB_NONE ? "post->seen    " : "doorbell->seen";

	printf("gpu bad rounds    %" PRIu64 " / %" PRIu64 "  (bad words total %" PRIu64 ")\n",
	       st->gpu_bad_rounds, st->gpu_rounds, st->gpu_bad_words);
	printf("%s    min=%" PRIu64 " avg=%" PRIu64 " max=%" PRIu64 " ns\n",
	       sig, st->seen_min, st->gpu_rounds ? st->seen_sum / st->gpu_rounds : 0,
	       st->seen_max);
	printf("%s    <1us %" PRIu64 " | <2us %" PRIu64 " | <5us %" PRIu64 " | <20us %" PRIu64
	       " | <100us %" PRIu64 " | >=100us %" PRIu64 "\n", sig, st->seen_bucket[0],
	       st->seen_bucket[1], st->seen_bucket[2], st->seen_bucket[3], st->seen_bucket[4],
	       st->seen_bucket[5]);
	DBG("gpu check lat     avg=%" PRIu64 " max=%" PRIu64 " ns  (delay D=%" PRIu64
	    "ns, cache maint %s)\n", st->gpu_rounds ? st->gpu_lat_sum / st->gpu_rounds : 0,
	    st->gpu_lat_max, o->delay_ns, o->cmo ? "on" : "off");
	if (mi->db != DB_NONE)
		DBG("                  门铃之后至少这么久 GPU 才开始读，是这个模式的盲区上界\n");
	else
		DBG("                  从发出 WR 算起，含传输时间；GPU 轮询的是本模式的信号本身\n");
	if (st->gpu_bad_rounds)
		printf("bad words/round   %.1f / %u\n",
		       (double)st->gpu_bad_words / st->gpu_bad_rounds, (unsigned)(o->win / 8));
	if (mi->neg)
		printf("verdict           %s\n",
		       st->gpu_bad_rounds ? "DETECTOR_OK：负对照抓到了旧数据，检测器有效"
					  : "DETECTOR_BLIND：负对照都测不出，正式结果无意义");
	else
		printf("verdict           %s\n",
		       st->gpu_bad_rounds || st->cqe_ooo
			   ? "FAIL：GPU 看到信号时读到旧数据，或 CQE 不符"
			   : "PASS：没观察到违例");
}

static void print_cpu_result(const struct ctx *c, const struct stats *st)
{
	printf("stale first-read  %" PRIu64 " / %" PRIu64 "  (never correct within 100ms: %"
	       PRIu64 ")\n", st->stale, st->checked, st->never);
	DBG("stale duration    <1us %" PRIu64 " | <10us %" PRIu64 " | <100us %" PRIu64
	    " | <1ms %" PRIu64 " | <100ms %" PRIu64 " | never %" PRIu64 "\n",
	    st->bucket[0], st->bucket[1], st->bucket[2], st->bucket[3], st->bucket[4],
	    st->bucket[5]);
	if (st->stale)
		printf("max stale         %" PRIu64 " ns\n", st->max_ns);
	printf("first-read lat    base=%" PRIu64 "ns  min=%" PRIu64 " avg=%" PRIu64 " max=%" PRIu64
	       " ns\n", c->rd_base_ns, st->rd_min, st->rd_n ? st->rd_sum / st->rd_n : 0,
	       st->rd_max);
	printf("first-read dist   <1us %" PRIu64 " | <2us %" PRIu64 " | <5us %" PRIu64
	       " | <20us %" PRIu64 " | <100us %" PRIu64 " | >=100us %" PRIu64 "\n",
	       st->rd_bucket[0], st->rd_bucket[1], st->rd_bucket[2], st->rd_bucket[3],
	       st->rd_bucket[4], st->rd_bucket[5]);
	DBG("                  读回的值总是正确不代表保序：PCIe 不许读越过前面的 posted 写，\n"
	    "                  数据仍在飞时这次读会被排在写后面。first-read 明显高于 base\n"
	    "                  就说明信号可见时数据还没落地，只是 CPU 的读把它推了过去。\n"
	    "                  用 -D 扫描：latency 回落到 base 的那个 D 即真实提前量。\n");
	printf("verdict           %s\n",
	       st->stale || st->cqe_ooo ? "FAIL：读到旧值或 CQE 不符"
					: "PASS：没读到旧值（再看 first-read 是否贴近 base）");
}

/* 一行汇总，供 run_all.sh 收集 */
static void print_result_line(const struct ctx *c, const struct opts *o, const struct stats *st,
			      uint64_t done, uint64_t elapsed_ns)
{
	const struct mode_info *mi = &modes[o->mode];
	int cpu = o->mode == M_CPU_READ;
	uint64_t n = cpu ? st->rd_n : st->gpu_rounds;
	uint64_t sum = cpu ? st->rd_sum : st->seen_sum;

	printf("RESULT mode=%s q=%u O=%d P=%d rounds=%" PRIu64 " secs=%.0f gbps=%.2f bad=%" PRIu64
	       " cqe_bad=%" PRIu64 " %s_avg_ns=%" PRIu64 " %s_max_ns=%" PRIu64 " base_ns=%" PRIu64
	       " verdict=%s\n",
	       mi->name, o->qdepth, o->mode == M_GPU_FLAG ? o->flag_order : -1,
	       polls_hbm(o->mode) ? gpu_poll_kind(o) : -1, done,
	       elapsed_ns / 1e9, elapsed_ns ? (double)done * o->size / elapsed_ns : 0.0,
	       cpu ? st->stale : st->gpu_bad_rounds, st->cqe_ooo,
	       cpu ? "rd" : "seen", n ? sum / n : 0, cpu ? "rd" : "seen",
	       cpu ? st->rd_max : st->seen_max, cpu ? c->rd_base_ns : 0, verdict_of(o, st));
}

static int run(struct ctx *c, const struct opts *o)
{
	const struct mode_info *mi = &modes[o->mode];
	struct stats st;
	uint64_t t_start = ticks();
	uint64_t avg_wait, elapsed_ns;
	uint64_t done = 0, posted = 0, limit = o->iters;

	memset(&st, 0, sizeof(st));
	if (o->mode == M_CPU_READ && calibrate(c, o) != 0)
		return -1;
	t_start = ticks();

	/*
	 * 流水线深度 Q：第 i 轮先补发第 i+Q-1 个 WR，再处理第 i 轮。
	 * 校验第 i 轮时 i+1..i+Q-1 仍在写别的区域，链路不空闲。
	 * 第 i+Q-1 个 WR 的区域就是上一轮刚校验完的那个，不会踩到正在校验的区域。
	 * Q=1 时退化为：发一个、等信号、校验。
	 * -t 到时后不再发新的 WR，已发出的照常校验完，所以每个 WR 都被检查过。
	 */
	for (; posted + 1 < o->qdepth && posted < limit; posted++)
		if (post_round(c, o, posted) != 0)
			return -1;

	for (uint64_t i = 0; i < limit; i++) {
		uint32_t slot = (uint32_t)(i % o->slots);
		uint32_t region = (uint32_t)(i % o->qdepth);
		uint64_t t0 = ticks();

		if (o->secs && limit > posted &&
		    t2ns(t0 - t_start) >= o->secs * 1000000000ULL)
			limit = posted > i ? posted : i + 1;
		if (posted < limit) {
			if (post_round(c, o, posted) != 0)
				return -1;
			posted++;
		}

		if (mi->cqe_first) {
			if (wait_cqe(c, &st, i) != 0)
				return -1;
			st.wait_ns_sum += t2ns(ticks() - t0);
		}

		/*
		 * -D：信号可见后先空转 D 纳秒再检查，期间不碰 HBM，
		 * 所以不会把在飞的写推下去。
		 *   cpu-read：first-read 延迟随 D 回落到 base 的那个 D 就是提前量。
		 *   门铃模式：D 很大仍报错 => GPU 自己缓存了旧值，不是乱序。
		 */
		if (o->delay_ns && (mi->cqe_first || mi->neg)) {
			uint64_t td = ticks();

			while (t2ns(ticks() - td) < o->delay_ns)
				;
		}

		if (o->mode == M_CPU_READ)
			check_window(c, o, &st, i, slot);
		else if (gpu_round(c, o, &st, i, slot, region) != 0)
			return -1;

		if (!mi->cqe_first) {
			int ret = mi->wait == WAIT_CQE ? cq_consume(c, &st, i) : wait_cqe(c, &st, i);

			if (ret != 0)
				return -1;
		}
		done = i + 1;

		/* 负对照只要证明检测器能抓到，攒够几条就收工。 */
		if (mi->neg && st.gpu_bad_rounds >= MAX_DETAIL) {
			DBG("\n[neg ] 已抓到 %" PRIu64 " 轮错误，提前结束\n", st.gpu_bad_rounds);
			break;
		}

		if (g_dbg && (i + 1) % PROGRESS_EVERY == 0 && isatty(STDOUT_FILENO)) {
			if (o->mode == M_CPU_READ)
				printf("\r[prog] %" PRIu64 "  stale=%" PRIu64 "  first-read avg=%"
				       PRIu64 "ns   ", i + 1, st.stale,
				       st.rd_n ? st.rd_sum / st.rd_n : 0);
			else
				printf("\r[prog] %" PRIu64 "  gpu bad rounds=%" PRIu64 "   ", i + 1,
				       st.gpu_bad_rounds);
			fflush(stdout);
		}
	}

	avg_wait = done ? st.wait_ns_sum / done : 0;
	elapsed_ns = t2ns(ticks() - t_start);
	DBG("\n");
	printf("---- %s  Q=%u  size=0x%" PRIx64 "  rounds=%" PRIu64 "  %.1f s  %.2f GB/s",
	       mi->name, o->qdepth, o->size, done, elapsed_ns / 1e9,
	       elapsed_ns ? (double)done * o->size / elapsed_ns : 0.0);
	if (o->mode == M_GPU_FLAG)
		printf("  flag order=%d", o->flag_order);
	if (polls_hbm(o->mode))
		printf("  poll=%d", gpu_poll_kind(o));
	printf("\n");
	DBG("mode              %s\n", mi->desc);
	if (mi->cqe_first)
		DBG("avg signal wait   %" PRIu64 " ns (data order=%d)\n", avg_wait, o->order);
	if (avg_wait && o->qdepth == 1)
		DBG("implied rate      %.2f GB/s  <- 远低于 lspci LnkSta 说明这是余量很大的慢工况\n",
		    (double)o->size / avg_wait);
	if (st.cqe_ooo || g_dbg)
		printf("cqe bad/ooo       %" PRIu64 "\n", st.cqe_ooo);

	if (o->mode == M_CPU_READ)
		print_cpu_result(c, &st);
	else
		print_gpu_result(o, &st);
	print_result_line(c, o, &st, done, elapsed_ns);
	fflush(stdout);
	return 0;
}

static void teardown(struct ctx *c)
{
	stop_gpu_checker(c);
	if (c->cq_reg && mc_host_unregister)
		(void)mc_host_unregister(c->cq_reg);
	if (c->tjetty)
		urma_unimport_jetty(c->tjetty);
	if (c->jetty)
		urma_delete_jetty(c->jetty);
	if (c->jfr)
		urma_delete_jfr(c->jfr);
	if (c->jfc)
		urma_delete_jfc(c->jfc);
	if (c->hbm_tseg)
		urma_unimport_seg(c->hbm_tseg);
	if (c->hbm_seg)
		urma_unregister_seg(c->hbm_seg);
	if (c->src_seg)
		urma_unregister_seg(c->src_seg);
	if (c->hbm_tid)
		urma_free_token_id(c->hbm_tid);
	if (c->win)
		munmap((void *)c->win, c->win_len);
	if (c->peek_fd > 0)
		close(c->peek_fd);
	if (c->hbm)
		mc_free(c->hbm);
	if (c->uctx)
		urma_delete_context(c->uctx);
	urma_uninit();
	free(c->src);
}

/* ---------------- main ---------------- */

static void usage(const char *p)
{
	printf("usage: %s [-m mode] [-d dev] [-e eid] [-g gpu] [-s size] [-n iters] [-k slots]\n"
	       "          [-w win] [-q depth] [-p base_pa] [-D delay_ns] [-o order] [-O order]\n"
	       "          [-J jfc_id] [-P poll] [-t secs] [-C] [-v]\n\n", p);
	printf("  -m 模式（默认 cpu-read）：\n");
	for (int m = 0; m < M_NR; m++)
		printf("     %-12s %s%s%s%s\n", modes[m].name, modes[m].desc,
		       modes[m].alias ? "（旧名 " : "", modes[m].alias ? modes[m].alias : "",
		       modes[m].alias ? "）" : "");
	printf("\n"
	       "  -n  轮数（默认 100000）\n"
	       "  -t  按时间跑：到时不再发新 WR，已发出的校验完再退出（不给 -n 就不限轮数）\n"
	       "  -v  调试输出：初始化细节、进度、最多 16 条逐条明细（默认只打 3 条）\n"
	       "  -s  每轮数据大小，4K 整数倍（默认 8M）\n"
	       "  -w  检查窗口 = 每个区域最后 W 字节，4K 整数倍\n"
	       "      GPU 校验默认整个区域（无序写下尾部不一定最后到）；cpu-read 默认 64K\n"
	       "  -q  流水线深度：同时在飞的 WR 数，各写一个区域（默认 1，< K）\n"
	       "      只用于 cpu-db-*、gpu-*\n"
	       "  -p  HBM 缓冲区起始 PA；默认从 dmesg GPU-TRACE 自动识别\n"
	       "  -D  看到 CQE 后空转多少纳秒再检查（cpu-read、门铃模式、neg）\n"
	       "  -o  数据 WR 的 place_order：0 无序（默认）1 松序 2 强序\n"
	       "  -O  gpu-flag 里 flag WR 的 place_order（默认 0）\n"
	       "  -J  gpu-cq-hbm 用的 JFC ID；默认取 dmesg 里 UCP JFC 号段的第一个\n"
	       "  -P  GPU 怎么轮询 HBM 里的字（cpu-db-hbm、gpu-flag、gpu-cq-hbm、neg-hbm）：\n"
	       "      0 volatile  1 每次先 __threadfence_system（默认）  2 atomicCAS\n"
	       "  -C  门铃写完、读回执前对 ctrl 的 cache line 做 dc civac\n");
}

static int parse_mode(const char *s, enum mode *m)
{
	for (int k = 0; k < M_NR; k++) {
		if (!strcmp(s, modes[k].name) || (modes[k].alias && !strcmp(s, modes[k].alias))) {
			*m = (enum mode)k;
			return 0;
		}
	}
	return -1;
}

static int parse(int argc, char **argv, struct opts *o)
{
	int ch;

	o->dev = "udmac1d1e2";
	o->size = 8UL << 20;
	o->iters = 100000;
	o->slots = 16;
	o->win = 64UL << 10;
	o->qdepth = 1;
	o->jfc_id = -1;
	o->poll = -1;
	o->mode = M_CPU_READ;
	while ((ch = getopt(argc, argv, "d:e:g:s:n:k:w:q:p:D:o:O:J:P:m:t:Cvh")) != -1) {
		switch (ch) {
		case 'd': o->dev = optarg; break;
		case 'e': o->eid = (uint32_t)strtoul(optarg, NULL, 0); break;
		case 'g': o->gpu = atoi(optarg); break;
		case 's': o->size = strtoull(optarg, NULL, 0); break;
		case 'n': o->iters = strtoull(optarg, NULL, 0); o->iters_set = 1; break;
		case 't': o->secs = strtoull(optarg, NULL, 0); break;
		case 'v': g_dbg = 1; break;
		case 'k': o->slots = (uint32_t)strtoul(optarg, NULL, 0); break;
		case 'w': o->win = strtoull(optarg, NULL, 0); o->win_set = 1; break;
		case 'q': o->qdepth = (uint32_t)strtoul(optarg, NULL, 0); break;
		case 'p': o->base_pa = strtoull(optarg, NULL, 0); break;
		case 'D': o->delay_ns = strtoull(optarg, NULL, 0); break;
		case 'o': o->order = atoi(optarg); break;
		case 'O': o->flag_order = atoi(optarg); break;
		case 'J': o->jfc_id = (int)strtol(optarg, NULL, 0); break;
		case 'P': o->poll = atoi(optarg); break;
		case 'C':
			if (!HAVE_CMO) {
				fprintf(stderr, "-C 只在 aarch64 上有效\n");
				return -1;
			}
			o->cmo = 1;
			break;
		case 'm':
			if (parse_mode(optarg, &o->mode) != 0) {
				fprintf(stderr, "unknown mode %s\n", optarg);
				return -1;
			}
			break;
		default:
			return -1;
		}
	}
	if (!o->size || o->size % PG || !o->win || o->win % PG || o->slots < 2 ||
	    o->slots > 0xffff || o->size > 0xffffffffULL || o->order < 0 || o->order > 2 ||
	    o->flag_order < 0 || o->flag_order > 2 || o->poll < -1 || o->poll > POLL_CAS)
		return -1;
	if (o->secs && !o->iters_set)
		o->iters = UINT64_MAX;
	if (o->win > o->size || (o->mode != M_CPU_READ && !o->win_set))
		o->win = o->size;
	/* 区域 r 上一轮的内容来自第 i-Q 个 WR，Q < K 保证它的 slot 与本轮不同。 */
	if (o->qdepth < 1 || o->qdepth > MAX_QDEPTH || o->qdepth >= o->slots)
		return -1;
	if (o->qdepth > 1 && !modes[o->mode].pipeline) {
		fprintf(stderr, "-q 不能用于 %s\n", modes[o->mode].name);
		return -1;
	}
	return 0;
}

int main(int argc, char **argv)
{
	struct opts o;
	struct ctx c;
	int ret = 1;

	setvbuf(stdout, NULL, _IOLBF, 0);
	memset(&o, 0, sizeof(o));
	memset(&c, 0, sizeof(c));
	if (parse(argc, argv, &o) != 0) {
		usage(argv[0]);
		return 1;
	}
	g_hz = tick_hz();
	c.cmo = o.cmo;
	DBG("=== udma_order_test mode=%s dev=%s eid=%u gpu=%d size=0x%" PRIx64 " K=%u win=0x%"
	    PRIx64 " Q=%u iters=%" PRIu64 " secs=%" PRIu64 " order=%d ===\n", modes[o.mode].name,
	    o.dev, o.eid, o.gpu, o.size, o.slots, o.win, o.qdepth, o.iters, o.secs, o.order);
	DBG("[mode] %s\n", modes[o.mode].desc);

	if (timer_selfcheck() != 0)
		return 1;
	if (load_maca() != 0 || setup(&c, &o) != 0)
		goto out;
	if (modes[o.mode].wait == WAIT_CQE && setup_cq(&c, &o) != 0)
		goto out;
	if (o.mode != M_CPU_READ && setup_gpu_checker(&c, &o) != 0)
		goto out;
	if (run(&c, &o) == 0)
		ret = 0;
out:
	teardown(&c);
	return ret;
}
