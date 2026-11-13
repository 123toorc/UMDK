/*
 * udma_order_test：UDMA 写 HBM 之后，消费者看到完成信号时能不能读到新数据。
 *
 * 单进程自环。URMA 只用来建 jetty/seg（一次性），每轮循环纯 UDMA 硬件搬运：
 *   WRITE  src[i%K] (DDR, S 字节) -> HBM，complete_enable=1
 *
 * HBM 第 w 个 8 字节字 = (slot+1) << 48 | w，slot = i % K。
 * 读到旧值时高 16 位的 tag 直接说明落后几轮。
 *
 * 三种模式（-m）：
 *
 *   cpu   CPU 轮询 CQE，然后通过 /dev/hbm_peek 的 mmap（Device-nGnRE）读 HBM。
 *         注意：PCIe 不许读越过前面的 posted 写，这个读会把在飞的写推下去，
 *         所以读回的值几乎总是对的 —— 真正的探针是第一次读的延迟，
 *         明显高于空闲基线就说明信号可见时数据还没落地。
 *
 *   gpu   CPU 轮询 CQE，然后写 ctrl[0] 敲门铃，常驻 GPU 算子读 HBM 校验。
 *         GPU 读 HBM 不走 PCIe，没有上面那个 flush，这才是 GDA 的真实消费者。
 *
 *   neg   负对照：发完 WQE 不等 CQE，立刻敲门铃让 GPU 算子去读。
 *         数据必定还在飞，必须报出错误，否则说明检测器根本无效。
 *
 * -D 在敲门铃前空转若干纳秒。gpu 模式下 D 很大仍报错，说明是 GPU 自己的
 * 缓存读到旧值，不是乱序。cpu 模式下用来扫出信号比数据落地早多少。
 *
 * 校验窗口 = 每个区域最后 W 字节（-w）。gpu/neg 默认校验整个区域：
 * place_order=0 时 WR 内部没有先后，尾部不一定最后落地，只看尾部会漏。
 * cpu 模式每次读都要过 PCIe，默认只看 64K；它需要窗口的物理地址，
 * 默认从 dmesg 的 GPU-TRACE 行自动识别，并在正式测试前做一次校准。
 *
 * -q 流水线深度（仅 gpu）：HBM 分 Q 个区域，同时有 Q 个 WR 在飞。
 * 校验第 i 轮时后面 Q-1 个 WR 还在写，验证链路满载时 CQE 也不早于数据。
 * 同时检查 CQE 是否严格按提交顺序回来。
 *
 * 检测范围：GPU 轮询 host 内存里的门铃，那个读的 completion 走的是和
 * UDMA 写同一条下行通路，PCIe 规定 completion 不能越过前面的 posted 写
 * （除非 TLP 带 Relaxed Ordering）。所以测到的是"CQE 是否早于数据被
 * 发出到 PCIe"，已经在链路上的写会被门铃顺带推下去 —— 真实 GDA 消费者
 * 也一样，这正是要验证的那一条。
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

enum mode { M_CPU, M_GPU, M_NEG };
static const char *mode_name[] = { "cpu", "gpu", "neg" };

#define MC_HOST_REGISTER_MAPPED 0x02
#define MAX_QDEPTH 32

int gpu_checker_start(void *dctrl, void *dhbm, unsigned long long region_bytes,
		      unsigned long long win_off, unsigned int nwords);
int gpu_checker_join(void);

struct opts {
	const char *dev;
	uint32_t eid;
	int gpu;
	uint64_t size;
	uint64_t iters;
	uint32_t slots;
	uint64_t win;
	int win_set;
	uint32_t qdepth;   /* gpu 模式同时在飞的 WR 数，每个写各自的 HBM 区域 */
	uint64_t base_pa;
	uint64_t delay_ns; /* 看到信号后、第一次读之前空转这么久 */
	int order;         /* 数据 WR 的 place_order：0 无序 1 松序 2 强序 */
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

	void *src;               /* DDR，K 份数据源 */
	void *hbm;               /* mcMalloc 得到的 GPU VA，qdepth 个 size 大小的区域 */
	uint64_t hbm_bytes;
	urma_target_seg_t *src_seg, *hbm_seg;
	urma_target_seg_t *hbm_tseg;

	int peek_fd;
	volatile uint64_t *win;  /* HBM 窗口的 CPU 映射 */
	uint64_t win_hbm_off;    /* 窗口在 HBM 缓冲区内的偏移 = S - W */
	uint64_t rd_base_ns;     /* 无 UDMA 流量时 BAR 读的最短延迟 */

	volatile uint32_t *ctrl; /* pinned host 内存，host 与 GPU 算子共用 */
	void *dctrl;             /* ctrl 的 GPU 侧地址 */
	int cmo;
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

	/* GPU 算子：报错的轮数，以及从敲门铃到拿到回执的耗时 */
	uint64_t gpu_rounds, gpu_bad_rounds, gpu_bad_words;
	uint64_t gpu_lat_sum, gpu_lat_max;
	uint64_t seen_sum, seen_min, seen_max; /* 敲门铃 -> host 看到 block 0 的 SEEN */
	uint64_t seen_bucket[NRD];

	uint64_t cqe_ooo;        /* CQE 的 user_ctx 与预期的 WR 序号不符 */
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

static inline void cmo_line(const volatile void *p)
{
	(void)p;
}
#define HAVE_CMO 0
#endif

static uint64_t g_hz;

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

	printf("[time] cntfrq=%" PRIu64 " Hz -> 分辨率 %.1f ns/tick\n", g_hz, 1e9 / (double)g_hz);
	for (int k = 0; k < 10000; k++) {
		uint64_t x = ticks(), d;

		d = ticks() - x;
		if (d < ov)
			ov = d;
	}
	printf("[time] 计时开销 %" PRIu64 " ns（测量下限）\n", t2ns(ov));

	clock_gettime(CLOCK_MONOTONIC, &a);
	t0 = ticks();
	nanosleep(&req, NULL);
	t1 = ticks();
	clock_gettime(CLOCK_MONOTONIC, &b);
	ref_ns = (uint64_t)(b.tv_sec - a.tv_sec) * 1000000000ULL + (b.tv_nsec - a.tv_nsec);
	our_ns = t2ns(t1 - t0);
	err = 100.0 * ((double)our_ns - (double)ref_ns) / (double)ref_ns;
	printf("[time] 对 100ms 比对 CLOCK_MONOTONIC：本计数器 %" PRIu64 "ns vs %" PRIu64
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

static int setup_jetty(struct ctx *c)
{
	urma_jfc_cfg_t jfc_cfg;
	urma_jfr_cfg_t jfr_cfg;
	urma_jetty_cfg_t jcfg;
	urma_rjetty_t rj;
	urma_token_t token;

	memset(&jfc_cfg, 0, sizeof(jfc_cfg));
	jfc_cfg.depth = 512;
	c->jfc = urma_create_jfc(c->uctx, &jfc_cfg);
	if (!c->jfc)
		return -1;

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
	jcfg.jfs_cfg.depth = 64;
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
	printf("[urma] jetty id=%u loopback bound\n", c->jetty->jetty_id.id);
	return 0;
}

static int setup(struct ctx *c, const struct opts *o)
{
	urma_device_t *dev;

	if (urma_init(NULL) != URMA_SUCCESS)
		return -1;
	dev = urma_get_device_by_name((char *)o->dev);
	if (!dev) {
		fprintf(stderr, "no device %s\n", o->dev);
		return -1;
	}
	c->uctx = urma_create_context(dev, o->eid);
	if (!c->uctx || setup_jetty(c) != 0) {
		fprintf(stderr, "urma context/jetty setup failed\n");
		return -1;
	}

	c->src = aligned_alloc(PG, (uint64_t)o->slots * o->size);
	if (!c->src)
		return -1;
	fill_src(c, o);

	c->hbm_bytes = (uint64_t)o->qdepth * o->size;
	if (mc_set_device(o->gpu) != 0 || mc_malloc(&c->hbm, c->hbm_bytes) != 0 || !c->hbm) {
		fprintf(stderr, "mcSetDevice/mcMalloc(%" PRIu64 ") failed\n", c->hbm_bytes);
		return -1;
	}

	c->hbm_tid = urma_alloc_token_id(c->uctx);
	if (!c->hbm_tid) {
		fprintf(stderr, "urma_alloc_token_id failed\n");
		return -1;
	}
	c->src_seg = reg_seg(c, "src/DDR", c->src, (uint64_t)o->slots * o->size, 0, NULL);
	c->hbm_seg = reg_seg(c, "hbm/GPU", c->hbm, c->hbm_bytes, 1, c->hbm_tid);
	if (!c->src_seg || !c->hbm_seg)
		return -1;
	c->hbm_tseg = import_self(c, c->hbm_seg);
	if (!c->hbm_tseg) {
		fprintf(stderr, "import_seg failed\n");
		return -1;
	}

	printf("[mem ] src  DDR  va=%p  size=%u x 0x%" PRIx64 "\n", c->src, o->slots, o->size);
	printf("[mem ] HBM  GPU  va=%p  size=%u x 0x%" PRIx64 "\n", c->hbm, o->qdepth, o->size);
	return 0;
}

/* GPU 算子的控制块：pinned host 内存，host 写门铃、算子回执。 */
static int setup_gpu_checker(struct ctx *c, const struct opts *o)
{
	unsigned int nwords = (unsigned int)(o->win / 8);

	c->ctrl = aligned_alloc(PG, PG);
	if (!c->ctrl)
		return -1;
	memset((void *)c->ctrl, 0, PG);

	if (mc_host_register((void *)c->ctrl, PG, MC_HOST_REGISTER_MAPPED) != 0) {
		fprintf(stderr, "mcHostRegister(ctrl) failed\n");
		return -1;
	}
	if (mc_get_device_ptr(&c->dctrl, (void *)c->ctrl, 0) != 0 || !c->dctrl) {
		fprintf(stderr, "mcHostGetDevicePointer(ctrl) failed\n");
		return -1;
	}
	if (gpu_checker_start(c->dctrl, c->hbm, o->size, c->win_hbm_off, nwords) != 0)
		return -1;

	printf("[gpu ] 常驻校验算子已启动：%u blocks x %u threads，ctrl=%p dctrl=%p\n"
	       "[gpu ] 每轮校验 %u 个 8B 字（区域内偏移 0x%" PRIx64 " 起%s），Q=%u 个区域\n",
	       CHECK_BLOCKS, CHECK_THREADS, (void *)c->ctrl, c->dctrl, nwords, c->win_hbm_off,
	       o->win == o->size ? "，即整个区域" : "", o->qdepth);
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

static void teardown(struct ctx *c, const struct opts *o)
{
	stop_gpu_checker(c);
	if (c->win)
		munmap((void *)c->win, o->win);
	if (c->peek_fd > 0)
		close(c->peek_fd);
	if (c->hbm_tseg)
		urma_unimport_seg(c->hbm_tseg);
	if (c->hbm_seg)
		urma_unregister_seg(c->hbm_seg);
	if (c->src_seg)
		urma_unregister_seg(c->src_seg);
	if (c->hbm_tid)
		urma_free_token_id(c->hbm_tid);
	if (c->hbm)
		mc_free(c->hbm);
	if (c->tjetty)
		urma_unimport_jetty(c->tjetty);
	if (c->jetty)
		urma_delete_jetty(c->jetty);
	if (c->jfr)
		urma_delete_jfr(c->jfr);
	if (c->jfc)
		urma_delete_jfc(c->jfc);
	if (c->uctx)
		urma_delete_context(c->uctx);
	urma_uninit();
	free(c->src);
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
		printf("[pa  ] 自动识别：gpu_va=%p -> PA 0x%" PRIx64 "（来自 dmesg GPU-TRACE）\n",
		       c->hbm, found);
	return found;
}

static int open_window(struct ctx *c, const struct opts *o)
{
	struct hbm_peek_win w;
	uint64_t base = o->base_pa;

	c->win_hbm_off = o->size - o->win;
	if (!base)
		base = pa_from_dmesg(c);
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

	c->peek_fd = open(HBM_PEEK_DEV, O_RDWR);
	if (c->peek_fd < 0) {
		fprintf(stderr, "open %s: %s（先 insmod hbm_peek.ko，并用 root 运行）\n",
			HBM_PEEK_DEV, strerror(errno));
		return -1;
	}
	w.pa = base + c->win_hbm_off;
	w.size = o->win;
	if (ioctl(c->peek_fd, HBM_PEEK_SET, &w) != 0) {
		fprintf(stderr, "HBM_PEEK_SET pa=0x%" PRIx64 ": %s\n", (uint64_t)w.pa, strerror(errno));
		return -1;
	}
	c->win = mmap(NULL, o->win, PROT_READ, MAP_SHARED, c->peek_fd, 0);
	if (c->win == MAP_FAILED) {
		c->win = NULL;
		fprintf(stderr, "mmap hbm_peek: %s\n", strerror(errno));
		return -1;
	}
	printf("[win ] HBM 缓冲区偏移 0x%" PRIx64 " 起 0x%" PRIx64 " 字节 -> PA 0x%" PRIx64
	       " -> CPU uva %p（Device-nGnRE）\n",
	       c->win_hbm_off, o->win, (uint64_t)w.pa, (void *)c->win);
	return 0;
}

static uint64_t kread(struct ctx *c, uint64_t off)
{
	struct hbm_peek_rd r = { .off = off, .val = 0 };

	if (ioctl(c->peek_fd, HBM_PEEK_READ, &r) != 0)
		return ~0ULL;
	return r.val;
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
				if (st->detail++ < MAX_DETAIL)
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

/*
 * 敲门铃让 GPU 算子校验第 region 个区域，等齐所有 block 的回执。
 * 先写 slot/region 再写 cmd，中间加屏障：算子看到 cmd 时参数必须已经正确。
 */
static int gpu_check_round(struct ctx *c, struct stats *st, uint64_t i, uint32_t slot,
			   uint32_t region)
{
	static const uint64_t lim[NRD - 1] = { 1000, 2000, 5000, 20000, 100000 };
	uint32_t cmd = (uint32_t)(i + 1);
	uint64_t t0, lat, seen, bad = 0;
	int first = -1, sb;

	c->ctrl[CTRL_SLOT] = slot;
	c->ctrl[CTRL_REGION] = region;
	__atomic_thread_fence(__ATOMIC_RELEASE);
	t0 = ticks();
	__atomic_store_n(&c->ctrl[CTRL_CMD], cmd, __ATOMIC_RELEASE);
	if (c->cmo)
		cmo_line(&c->ctrl[CTRL_CMD]);

	/* 门铃延迟：只到 block 0 开始读 HBM 为止，这才是 CQE 之后的盲区。 */
	for (;;) {
		if (c->cmo)
			cmo_line(&c->ctrl[CTRL_SEEN]);
		if (__atomic_load_n(&c->ctrl[CTRL_SEEN], __ATOMIC_ACQUIRE) == cmd)
			break;
		if (t2ns(ticks() - t0) > WAIT_TIMEOUT_NS) {
			fprintf(stderr, "GPU checker never saw doorbell iter=%" PRIu64 " seen=%u\n", i,
				c->ctrl[CTRL_SEEN]);
			return -1;
		}
	}
	seen = t2ns(ticks() - t0);
	st->seen_sum += seen;
	if (!st->seen_min || seen < st->seen_min)
		st->seen_min = seen;
	if (seen > st->seen_max)
		st->seen_max = seen;
	for (sb = 0; sb < NRD - 1 && seen >= lim[sb]; sb++)
		;
	st->seen_bucket[sb]++;

	for (int b = 0; b < CHECK_BLOCKS; b++) {
		volatile uint32_t *blk = c->ctrl + CTRL_BLK_BASE + b * CTRL_BLK_STRIDE;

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
			if (first < 0 || blk[BLK_OFF] < c->ctrl[CTRL_BLK_BASE + first * CTRL_BLK_STRIDE + BLK_OFF])
				first = b;
		}
	}
	lat = t2ns(ticks() - t0);
	st->gpu_lat_sum += lat;
	if (lat > st->gpu_lat_max)
		st->gpu_lat_max = lat;
	st->gpu_rounds++;

	if (bad) {
		volatile uint32_t *blk = c->ctrl + CTRL_BLK_BASE + first * CTRL_BLK_STRIDE;
		uint64_t got = ((uint64_t)blk[BLK_HI] << 32) | blk[BLK_LO];

		st->gpu_bad_rounds++;
		st->gpu_bad_words += bad;
		if (st->detail++ < MAX_DETAIL)
			printf("  [gpu-stale] iter=%" PRIu64 " region=%u slot=%u bad_words=%" PRIu64
			       " first_off=0x%x got=0x%016" PRIx64 " (tag=%" PRIu64 " want_tag=%u)"
			       " lat=%" PRIu64 "ns\n", i, region, slot, bad, blk[BLK_OFF], got,
			       got >> TAG_SHIFT, slot + 1, lat);
	}
	return 0;
}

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

	if (st->detail++ >= MAX_DETAIL)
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
			 uint32_t slot, uint64_t woff, uint64_t want, uint64_t first)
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
		resolve_word(c, o, st, i, slot, woff, want, first);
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
		resolve_word(c, o, st, i, slot, woff, want, first);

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

		printf("[cal ] off=0x%" PRIx64 " want=0x%016" PRIx64 " mmap=0x%016" PRIx64
		       " readq=0x%016" PRIx64 "\n", c->win_hbm_off + off[k], want, u, kv);
		if (u != want || kv != want) {
			fprintf(stderr, "[cal ] FAIL：窗口内容与 UDMA 写入不符 —— PA 填错或 HBM 不连续，停止\n");
			return -1;
		}
	}
	printf("[cal ] PASS：窗口 PA 正确\n");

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
		printf("[base] 空闲 BAR 读延迟 min=%" PRIu64 "ns avg=%" PRIu64 "ns（无 UDMA 流量）\n",
		       min, sum / RD_BASE_SAMPLES);
	}
	return 0;
}

static int run(struct ctx *c, const struct opts *o)
{
	struct stats st;
	uint64_t t_start = ticks();
	uint64_t avg_wait, elapsed_ns;
	uint64_t done = 0, posted = 0;

	memset(&st, 0, sizeof(st));
	if (o->mode == M_CPU && calibrate(c, o) != 0)
		return -1;

	/*
	 * 流水线深度 Q：第 i 轮先补发第 i+Q-1 个 WR，再等第 i 个的 CQE 并校验。
	 * 校验第 i 轮时 i+1..i+Q-1 仍在写别的区域，链路不空闲。
	 * 第 i+Q-1 个 WR 的区域就是上一轮刚校验完的那个，不会踩到正在校验的区域。
	 * Q=1 时退化为：发一个、等 CQE、校验。
	 */
	for (; posted + 1 < o->qdepth && posted < o->iters; posted++) {
		if (post_iter(c, o, posted, (uint32_t)(posted % o->slots),
			      (uint32_t)(posted % o->qdepth)) != 0) {
			fprintf(stderr, "post iter=%" PRIu64 " failed\n", posted);
			return -1;
		}
	}

	for (uint64_t i = 0; i < o->iters; i++) {
		uint32_t slot = (uint32_t)(i % o->slots);
		uint32_t region = (uint32_t)(i % o->qdepth);
		uint64_t t0 = ticks();

		if (posted < o->iters) {
			if (post_iter(c, o, posted, (uint32_t)(posted % o->slots),
				      (uint32_t)(posted % o->qdepth)) != 0) {
				fprintf(stderr, "post iter=%" PRIu64 " failed\n", posted);
				return -1;
			}
			posted++;
		}

		/* neg 模式故意不等 CQE：数据必定还在飞，检测器必须报错。 */
		if (o->mode != M_NEG && wait_cqe(c, &st, i) != 0)
			return -1;
		st.wait_ns_sum += t2ns(ticks() - t0);

		/*
		 * -D：信号可见后先空转 D 纳秒再检查，期间不碰 HBM，
		 * 所以不会把在飞的写推下去。
		 *   cpu 模式：first-read 延迟随 D 回落到 base 的那个 D 就是提前量。
		 *   gpu 模式：D 很大仍报错 => GPU 自己缓存了旧值，不是乱序。
		 */
		if (o->delay_ns) {
			uint64_t td = ticks();

			while (t2ns(ticks() - td) < o->delay_ns)
				;
		}

		if (o->mode == M_CPU)
			check_window(c, o, &st, i, slot);
		else if (gpu_check_round(c, &st, i, slot, region) != 0)
			return -1;

		if (o->mode == M_NEG && wait_cqe(c, &st, i) != 0)
			return -1;
		done = i + 1;

		/* 负对照只要证明检测器能抓到，攒够几条明细就收工。 */
		if (o->mode == M_NEG && st.gpu_bad_rounds >= MAX_DETAIL) {
			printf("\n[neg ] 已抓到 %" PRIu64 " 轮错误，提前结束\n", st.gpu_bad_rounds);
			break;
		}

		if ((i + 1) % PROGRESS_EVERY == 0) {
			if (o->mode == M_CPU)
				printf("\r[prog] %" PRIu64 "/%" PRIu64 "  stale=%" PRIu64
				       "  first-read avg=%" PRIu64 "ns   ", i + 1, o->iters,
				       st.stale, st.rd_n ? st.rd_sum / st.rd_n : 0);
			else
				printf("\r[prog] %" PRIu64 "/%" PRIu64 "  gpu bad rounds=%" PRIu64
				       "   ", i + 1, o->iters, st.gpu_bad_rounds);
			fflush(stdout);
		}
	}

	avg_wait = done ? st.wait_ns_sum / done : 0;
	elapsed_ns = t2ns(ticks() - t_start);
	printf("\n\n========== result: mode=%s size=0x%" PRIx64 " win=0x%" PRIx64 " Q=%u iters=%"
	       PRIu64 "/%" PRIu64 " ==========\n", mode_name[o->mode], o->size, o->win, o->qdepth,
	       done, o->iters);
	printf("elapsed           %.3f s, avg signal wait %" PRIu64 " ns\n", elapsed_ns / 1e9,
	       avg_wait);
	if (avg_wait && o->qdepth == 1)
		printf("implied rate      %.2f GB/s (order=%d)  <- 远低于 lspci LnkSta 说明\n"
		       "                  这是个余量很大的慢工况，测不出窗口不代表保序\n",
		       (double)o->size / avg_wait, o->order);
	if (elapsed_ns)
		printf("throughput        %.2f GB/s 含校验时间 (order=%d)\n",
		       (double)done * o->size / elapsed_ns, o->order);
	printf("cqe out-of-order  %" PRIu64 "\n", st.cqe_ooo);

	if (o->mode != M_CPU) {
		printf("gpu rounds        %" PRIu64 "\n", st.gpu_rounds);
		printf("gpu bad rounds    %" PRIu64 "  (bad words total %" PRIu64 ")\n",
		       st.gpu_bad_rounds, st.gpu_bad_words);
		printf("gpu check lat     avg=%" PRIu64 " max=%" PRIu64 " ns  (delay D=%" PRIu64
		       "ns)\n", st.gpu_rounds ? st.gpu_lat_sum / st.gpu_rounds : 0, st.gpu_lat_max,
		       o->delay_ns);
		printf("doorbell->seen    min=%" PRIu64 " avg=%" PRIu64 " max=%" PRIu64
		       " ns  (cache maint %s)\n", st.seen_min,
		       st.gpu_rounds ? st.seen_sum / st.gpu_rounds : 0, st.seen_max,
		       o->cmo ? "on" : "off");
		printf("doorbell->seen    <1us %" PRIu64 " | <2us %" PRIu64 " | <5us %" PRIu64
		       " | <20us %" PRIu64 " | <100us %" PRIu64 " | >=100us %" PRIu64 "\n",
		       st.seen_bucket[0], st.seen_bucket[1], st.seen_bucket[2], st.seen_bucket[3],
		       st.seen_bucket[4], st.seen_bucket[5]);
		printf("                  这是盲区的上界：CQE 之后至少这么久 GPU 才开始读，\n"
		       "                  比数据早到不超过这个量的 CQE 测不出来\n");
		if (st.gpu_bad_rounds)
			printf("bad words/round   %.1f / %u（每轮校验的字数）\n",
			       (double)st.gpu_bad_words / st.gpu_bad_rounds, (unsigned)(o->win / 8));
		if (o->mode == M_NEG)
			printf("verdict           %s\n",
			       st.gpu_bad_rounds
				   ? "DETECTOR WORKS (negative control caught stale data)"
				   : "DETECTOR BLIND — 负对照都测不出，正式结果无意义");
		else
			printf("verdict           %s\n",
			       st.gpu_bad_rounds || st.cqe_ooo
				   ? "ORDER VIOLATION: CQE 可见时 GPU 读到旧数据，或 CQE 乱序"
				   : "no violation observed (先确认 -m neg 能报错)");
		return 0;
	}

	printf("checked iters     %" PRIu64 "\n", st.checked);
	printf("stale first-read  %" PRIu64 "  (never correct within 100ms: %" PRIu64 ")\n",
	       st.stale, st.never);
	printf("stale duration    <1us %" PRIu64 " | <10us %" PRIu64 " | <100us %" PRIu64
	       " | <1ms %" PRIu64 " | <100ms %" PRIu64 " | never %" PRIu64 "\n",
	       st.bucket[0], st.bucket[1], st.bucket[2], st.bucket[3], st.bucket[4], st.bucket[5]);
	printf("max stale         %" PRIu64 " ns\n", st.max_ns);
	printf("first-read lat    base=%" PRIu64 "ns  min=%" PRIu64 " avg=%" PRIu64 " max=%" PRIu64
	       " ns  (delay D=%" PRIu64 "ns)\n", c->rd_base_ns, st.rd_min,
	       st.rd_n ? st.rd_sum / st.rd_n : 0, st.rd_max, o->delay_ns);
	printf("first-read dist   <1us %" PRIu64 " | <2us %" PRIu64 " | <5us %" PRIu64
	       " | <20us %" PRIu64 " | <100us %" PRIu64 " | >=100us %" PRIu64 "\n",
	       st.rd_bucket[0], st.rd_bucket[1], st.rd_bucket[2], st.rd_bucket[3], st.rd_bucket[4],
	       st.rd_bucket[5]);
	printf("                  读回的值总是正确不代表保序：PCIe 不许读越过前面的 posted 写，\n"
	       "                  数据仍在飞时这次读会被排在写后面。first-read 明显高于 base\n"
	       "                  就说明信号可见时数据还没落地，只是 CPU 的读把它推了过去。\n"
	       "                  用 -D 扫描：latency 回落到 base 的那个 D 即真实提前量。\n");
	printf("verdict           %s\n",
	       st.stale ? "ORDER VIOLATION OBSERVED" : "no stale value seen (see first-read lat)");
	return 0;
}

/* ---------------- main ---------------- */

static void usage(const char *p)
{
	printf("usage: %s [-d dev] [-e eid] [-g gpu] [-s size] [-n iters] [-k slots]\n"
	       "          [-w win] [-q depth] [-p base_pa] [-D delay_ns] [-m cpu|gpu|neg]\n"
	       "  -m cpu  等 CQE 后 CPU 读 HBM 校验（读会 flush，看 first-read 延迟）\n"
	       "  -m gpu  等 CQE 后敲门铃，常驻 GPU 算子读 HBM 校验（GDA 的真实消费者）\n"
	       "  -m neg  负对照：不等 CQE 直接敲门铃，必须报错\n"
	       "  -s  每轮数据大小，4K 整数倍（默认 8M）\n"
	       "  -w  检查窗口 = 每个区域最后 W 字节，4K 整数倍\n"
	       "      gpu/neg 默认整个区域（无序写下尾部不一定最后到）；cpu 默认 64K\n"
	       "  -q  gpu 模式的流水线深度：同时在飞的 WR 数，各写一个区域（默认 1，< K）\n"
	       "      校验第 i 轮时后面 Q-1 个 WR 还在写，验证满载下 CQE 也不早于数据\n"
	       "  -p  HBM 缓冲区起始 PA，仅 cpu 模式用；默认从 dmesg GPU-TRACE 自动识别\n"
	       "  -D  看到 CQE 后空转多少纳秒再检查\n"
	       "  -C  门铃写完、读回执前对 ctrl 的 cache line 做 dc civac（gpu/neg）\n"
	       "      GPU 读 host 内存若不 snoop CPU cache，不加它门铃要等 line 被换出才可见\n"
	       "  -o  数据 WR 的 place_order：0 无序（默认，接近真实用法）1 松序 2 强序\n"
	       "      强序会把每笔写串行化，带宽掉一个数量级，余量大到测不出任何窗口\n", p);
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
	o->mode = M_CPU;
	while ((ch = getopt(argc, argv, "d:e:g:s:n:k:w:q:p:D:o:m:Ch")) != -1) {
		switch (ch) {
		case 'd': o->dev = optarg; break;
		case 'e': o->eid = (uint32_t)strtoul(optarg, NULL, 0); break;
		case 'g': o->gpu = atoi(optarg); break;
		case 's': o->size = strtoull(optarg, NULL, 0); break;
		case 'n': o->iters = strtoull(optarg, NULL, 0); break;
		case 'k': o->slots = (uint32_t)strtoul(optarg, NULL, 0); break;
		case 'w': o->win = strtoull(optarg, NULL, 0); o->win_set = 1; break;
		case 'q': o->qdepth = (uint32_t)strtoul(optarg, NULL, 0); break;
		case 'p': o->base_pa = strtoull(optarg, NULL, 0); break;
		case 'D': o->delay_ns = strtoull(optarg, NULL, 0); break;
		case 'o': o->order = atoi(optarg); break;
		case 'C':
			if (!HAVE_CMO) {
				fprintf(stderr, "-C 只在 aarch64 上有效\n");
				return -1;
			}
			o->cmo = 1;
			break;
		case 'm':
			for (o->mode = 0; o->mode <= M_NEG; o->mode++)
				if (!strcmp(optarg, mode_name[o->mode]))
					break;
			if (o->mode > M_NEG)
				return -1;
			break;
		default:
			return -1;
		}
	}
	if (!o->size || o->size % PG || !o->win || o->win % PG || o->slots < 2 ||
	    o->slots > 0xffff || o->size > 0xffffffffULL || o->order < 0 || o->order > 2)
		return -1;
	if (o->win > o->size || (o->mode != M_CPU && !o->win_set))
		o->win = o->size;
	/* 区域 r 上一轮的内容来自第 i-Q 个 WR，Q < K 保证它的 slot 与本轮不同。 */
	if (o->qdepth < 1 || o->qdepth > MAX_QDEPTH || o->qdepth >= o->slots)
		return -1;
	if (o->qdepth > 1 && o->mode != M_GPU) {
		fprintf(stderr, "-q 只用于 -m gpu\n");
		return -1;
	}
	return 0;
}

int main(int argc, char **argv)
{
	struct opts o;
	struct ctx c;
	int ret = 1;

	memset(&o, 0, sizeof(o));
	memset(&c, 0, sizeof(c));
	if (parse(argc, argv, &o) != 0) {
		usage(argv[0]);
		return 1;
	}
	g_hz = tick_hz();
	c.cmo = o.cmo;
	printf("=== udma_order_test mode=%s dev=%s eid=%u gpu=%d size=0x%" PRIx64 " K=%u win=0x%"
	       PRIx64 " Q=%u iters=%" PRIu64 " order=%d ===\n", mode_name[o.mode], o.dev, o.eid,
	       o.gpu, o.size, o.slots, o.win, o.qdepth, o.iters, o.order);

	if (timer_selfcheck() != 0)
		return 1;
	if (load_maca() != 0 || setup(&c, &o) != 0)
		goto out;
	c.win_hbm_off = o.size - o.win;
	if (o.mode == M_CPU) {
		if (open_window(&c, &o) != 0)
			goto out;
	} else if (setup_gpu_checker(&c, &o) != 0) {
		goto out;
	}
	if (run(&c, &o) == 0)
		ret = 0;
out:
	teardown(&c, &o);
	return ret;
}
