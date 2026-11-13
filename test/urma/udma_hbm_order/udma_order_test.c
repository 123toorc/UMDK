/*
 * udma_order_test：UDMA 先写 HBM、再写 DDR，CPU 在 DDR 看到 flag 后立即读 HBM，
 * 检查是否读到旧数据（跨目的地写序问题）。
 *
 * 单进程自环。URMA 只用来建 jetty/seg（一次性），每轮循环纯 UDMA 硬件搬运：
 *
 *   WR1  WRITE  src[i%K] (DDR, S 字节) -> HBM          数据
 *   WR2  WRITE  flag_src (DDR, 8 字节) -> flag (DDR)   值 = i+1，place_order=STRONG
 *   CPU  轮询 flag == i+1
 *   CPU  立刻通过 /dev/hbm_peek 的 mmap（Device-nGnRE）读 HBM 窗口
 *        先读窗口最后 8 字节，再读窗口内每个 4K 边界
 *        读到旧值不立即判错，继续读到正确为止并计时
 *
 * HBM 第 w 个 8 字节字的期望值 = (slot+1) << 48 | w，slot = i % K。
 * 读到旧值时 tag 直接说明落后几轮。
 *
 * 模式（-m）：
 *   flag      默认，见上
 *   cqe       只发 WR1，CPU 轮询 CQE（CQE 在 DDR）后读 HBM
 *   neg-first 负对照：先发 WR2 再发 WR1，必须能测出错误
 *   neg-order 负对照：WR2 place_order=NO_ORDER（硬件可能仍保序，结果可以为 0）
 *   blast     不检查，只灌流量，用作另一个进程的背景负载（不需要 hbm_peek）
 *
 * HBM 窗口 = 缓冲区最后 W 字节（-w，默认 4K）。用户提供缓冲区起始 PA（-p，
 * 或运行中按提示输入），程序按 PA 连续计算窗口 PA，并在正式测试前做一次校准。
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

#define PG 4096UL
#define TAG_SHIFT 48
#define IDX_MASK ((1ULL << TAG_SHIFT) - 1)
#define STALE_TIMEOUT_NS 100000000ULL /* 100ms 仍不正确 => 判为“永远不到” */
#define WAIT_TIMEOUT_NS 2000000000ULL /* 等 flag / CQE 超时 2s */
#define MAX_DETAIL 16
#define NBUCKET 6

enum mode { M_FLAG, M_CQE, M_NEG_FIRST, M_NEG_ORDER, M_BLAST };
static const char *mode_name[] = { "flag", "cqe", "neg-first", "neg-order", "blast" };

struct opts {
	const char *dev;
	uint32_t eid;
	int gpu;
	uint64_t size;
	uint64_t iters;
	uint32_t slots;
	uint64_t win;
	uint64_t base_pa;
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
	uint64_t *flag;          /* DDR，[0]=flag 目标，[8]=flag 源 */
	void *hbm;               /* mcMalloc 得到的 GPU VA */
	urma_target_seg_t *src_seg, *flag_seg, *hbm_seg;
	urma_target_seg_t *flag_tseg, *hbm_tseg;

	int peek_fd;
	volatile uint64_t *win;  /* HBM 窗口的 CPU 映射 */
	uint64_t win_hbm_off;    /* 窗口在 HBM 缓冲区内的偏移 = S - W */
};

struct stats {
	uint64_t checked;
	uint64_t stale;          /* 第一次读就是旧值的轮数 */
	uint64_t never;          /* 100ms 内都没变正确 */
	uint64_t bucket[NBUCKET];/* 旧值持续时间：<1us <10us <100us <1ms <100ms never */
	uint64_t max_ns;
	uint64_t wait_ns_sum;    /* 从发出到 CPU 看到信号的时间 */
	int detail;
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
#endif

static uint64_t g_hz;

static inline uint64_t t2ns(uint64_t t)
{
	return (uint64_t)((__uint128_t)t * 1000000000ULL / g_hz);
}

/* ---------------- MACA ---------------- */

static int (*mc_set_device)(int);
static int (*mc_malloc)(void **, size_t);
static int (*mc_free)(void *);

static int load_maca(void)
{
	void *h = dlopen("libmcruntime.so", RTLD_NOW | RTLD_GLOBAL);

	if (!h) {
		fprintf(stderr, "dlopen libmcruntime.so: %s\n", dlerror());
		return -1;
	}
	mc_set_device = (int (*)(int))dlsym(h, "mcSetDevice");
	mc_malloc = (int (*)(void **, size_t))dlsym(h, "mcMalloc");
	mc_free = (int (*)(void *))dlsym(h, "mcFree");
	if (!mc_set_device || !mc_malloc || !mc_free) {
		fprintf(stderr, "missing mcSetDevice/mcMalloc/mcFree\n");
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
	c->flag = aligned_alloc(PG, PG);
	if (!c->src || !c->flag)
		return -1;
	memset(c->flag, 0, PG);
	fill_src(c, o);

	if (mc_set_device(o->gpu) != 0 || mc_malloc(&c->hbm, o->size) != 0 || !c->hbm) {
		fprintf(stderr, "mcSetDevice/mcMalloc(%" PRIu64 ") failed\n", o->size);
		return -1;
	}

	c->hbm_tid = urma_alloc_token_id(c->uctx);
	if (!c->hbm_tid) {
		fprintf(stderr, "urma_alloc_token_id failed\n");
		return -1;
	}
	c->src_seg = reg_seg(c, "src/DDR", c->src, (uint64_t)o->slots * o->size, 0, NULL);
	c->flag_seg = reg_seg(c, "flag/DDR", c->flag, PG, 0, NULL);
	c->hbm_seg = reg_seg(c, "hbm/GPU", c->hbm, o->size, 1, c->hbm_tid);
	if (!c->src_seg || !c->flag_seg || !c->hbm_seg)
		return -1;
	c->flag_tseg = import_self(c, c->flag_seg);
	c->hbm_tseg = import_self(c, c->hbm_seg);
	if (!c->flag_tseg || !c->hbm_tseg) {
		fprintf(stderr, "import_seg failed\n");
		return -1;
	}

	printf("[mem ] src  DDR  va=%p  size=%u x 0x%" PRIx64 "\n", c->src, o->slots, o->size);
	printf("[mem ] flag DDR  va=%p\n", (void *)c->flag);
	printf("[mem ] HBM  GPU  va=%p  size=0x%" PRIx64 "\n", c->hbm, o->size);
	return 0;
}

static void teardown(struct ctx *c, const struct opts *o)
{
	if (c->win)
		munmap((void *)c->win, o->win);
	if (c->peek_fd > 0)
		close(c->peek_fd);
	if (c->hbm_tseg)
		urma_unimport_seg(c->hbm_tseg);
	if (c->flag_tseg)
		urma_unimport_seg(c->flag_tseg);
	if (c->hbm_seg)
		urma_unregister_seg(c->hbm_seg);
	if (c->flag_seg)
		urma_unregister_seg(c->flag_seg);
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
	free(c->flag);
}

/* ---------------- hbm_peek 窗口 ---------------- */

/*
 * 从 dmesg 里认本次 mcMalloc 的 HBM 物理地址。
 * udma 在 pin 成功时打印：
 *   [GPU-TRACE] pin OK provider=metax gpu_va=0x.. mapped=0x.. ... nents=1 first_pa=0x..
 * 取 gpu_va 命中、nents=1、mapped 够大的最后一条。
 */
static uint64_t pa_from_dmesg(const struct ctx *c, const struct opts *o)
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
		if (gpu_va != (uint64_t)(uintptr_t)c->hbm || mapped < o->size)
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
		base = pa_from_dmesg(c, o);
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

/* 一次 post 一条链（一次门铃）。返回 0 成功。 */
static int post_iter(struct ctx *c, const struct opts *o, uint64_t i, uint32_t slot, int with_flag,
		     int flag_first, int flag_order)
{
	urma_jfs_wr_t data, flag, *bad = NULL;
	urma_sge_t ds, dd, fs, fd;
	uint64_t src = (uint64_t)(uintptr_t)c->src + (uint64_t)slot * o->size;

	make_wr(&data, &ds, &dd, c->tjetty, src, c->src_seg, tseg_base(c->hbm_tseg), c->hbm_tseg,
		(uint32_t)o->size, URMA_NO_ORDER, 0, i);
	if (!with_flag) {
		data.flag.bs.complete_enable = 1;
		return urma_post_jetty_send_wr(c->jetty, &data, &bad);
	}

	c->flag[1] = i + 1;
	make_wr(&flag, &fs, &fd, c->tjetty, (uint64_t)(uintptr_t)&c->flag[1], c->flag_seg,
		tseg_base(c->flag_tseg), c->flag_tseg, 8, flag_order, 0, i);
	if (flag_first) {
		data.flag.bs.place_order = URMA_STRONG_ORDER;
		data.flag.bs.complete_enable = 1;
		flag.next = &data;
		return urma_post_jetty_send_wr(c->jetty, &flag, &bad);
	}
	flag.flag.bs.complete_enable = 1;
	data.next = &flag;
	return urma_post_jetty_send_wr(c->jetty, &data, &bad);
}

static int wait_cqe(struct ctx *c)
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
			return 0;
		}
		if (n < 0 || t2ns(ticks() - t0) > WAIT_TIMEOUT_NS) {
			fprintf(stderr, "poll_jfc %s\n", n < 0 ? "error" : "timeout");
			return -1;
		}
	}
}

static int wait_flag(struct ctx *c, uint64_t want)
{
	uint64_t t0 = ticks();

	while (__atomic_load_n(&c->flag[0], __ATOMIC_ACQUIRE) != want) {
		if (t2ns(ticks() - t0) > WAIT_TIMEOUT_NS) {
			fprintf(stderr, "flag timeout want=%" PRIu64 " got=%" PRIu64 "\n", want,
				c->flag[0]);
			return -1;
		}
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

/* 读一个字；若不对，持续读直到正确或超时。返回是否第一次就正确。 */
static int check_word(struct ctx *c, const struct opts *o, struct stats *st, uint64_t i,
		      uint32_t slot, uint64_t woff)
{
	uint64_t want = expect_word(slot, c->win_hbm_off + woff);
	volatile uint64_t *p = c->win + woff / 8;
	uint64_t first = *p, v = first, t0, reads = 1;
	int ok;

	if (first == want)
		return 1;
	t0 = ticks();
	do {
		v = *p;
		reads++;
	} while (v != want && t2ns(ticks() - t0) < STALE_TIMEOUT_NS);
	ok = (v == want);
	record(st, i, c->win_hbm_off + woff, want, first, o->slots, t2ns(ticks() - t0), ok, reads);
	return 0;
}

static void check_window(struct ctx *c, const struct opts *o, struct stats *st, uint64_t i,
			 uint32_t slot)
{
	int bad = 0;

	rmb_ld();
	bad |= !check_word(c, o, st, i, slot, o->win - 8);
	for (uint64_t off = 0; off < o->win; off += PG)
		bad |= !check_word(c, o, st, i, slot, off);
	(void)bad;
	st->checked++;
}

/* 校准：发一轮、等 CQE、睡 1ms，再读窗口首尾；对不上说明 PA 填错或不连续。 */
static int calibrate(struct ctx *c, const struct opts *o)
{
	uint32_t slot = o->slots - 1;
	uint64_t off[2] = { 0, o->win - 8 };

	if (post_iter(c, o, 0, slot, 0, 0, 0) != 0 || wait_cqe(c) != 0)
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
	return 0;
}

static int run(struct ctx *c, const struct opts *o)
{
	struct stats st;
	uint64_t t_start = ticks();

	memset(&st, 0, sizeof(st));
	if (o->mode != M_BLAST && calibrate(c, o) != 0)
		return -1;

	for (uint64_t i = 0; i < o->iters; i++) {
		uint32_t slot = (uint32_t)(i % o->slots);
		uint64_t t0 = ticks();
		int rc;

		switch (o->mode) {
		case M_CQE:
		case M_BLAST:
			rc = post_iter(c, o, i, slot, 0, 0, 0);
			break;
		case M_NEG_FIRST:
			rc = post_iter(c, o, i, slot, 1, 1, URMA_NO_ORDER);
			break;
		case M_NEG_ORDER:
			rc = post_iter(c, o, i, slot, 1, 0, URMA_NO_ORDER);
			break;
		default:
			rc = post_iter(c, o, i, slot, 1, 0, URMA_STRONG_ORDER);
		}
		if (rc != 0) {
			fprintf(stderr, "post iter=%" PRIu64 " rc=%d\n", i, rc);
			return -1;
		}

		if (o->mode == M_CQE || o->mode == M_BLAST) {
			if (wait_cqe(c) != 0)
				return -1;
		} else if (wait_flag(c, i + 1) != 0) {
			return -1;
		}
		st.wait_ns_sum += t2ns(ticks() - t0);

		if (o->mode != M_BLAST)
			check_window(c, o, &st, i, slot);

		if (o->mode != M_CQE && o->mode != M_BLAST && wait_cqe(c) != 0)
			return -1;

		if ((i + 1) % 100000 == 0)
			printf("[prog] %" PRIu64 "/%" PRIu64 " stale=%" PRIu64 "\n", i + 1, o->iters,
			       st.stale);
	}

	printf("\n========== result: mode=%s size=0x%" PRIx64 " win=0x%" PRIx64 " iters=%" PRIu64
	       " ==========\n", mode_name[o->mode], o->size, o->win, o->iters);
	printf("elapsed           %.3f s, avg signal wait %" PRIu64 " ns\n",
	       t2ns(ticks() - t_start) / 1e9, o->iters ? st.wait_ns_sum / o->iters : 0);
	if (o->mode == M_BLAST)
		return 0;
	printf("checked iters     %" PRIu64 "\n", st.checked);
	printf("stale first-read  %" PRIu64 "  (never correct within 100ms: %" PRIu64 ")\n",
	       st.stale, st.never);
	printf("stale duration    <1us %" PRIu64 " | <10us %" PRIu64 " | <100us %" PRIu64
	       " | <1ms %" PRIu64 " | <100ms %" PRIu64 " | never %" PRIu64 "\n",
	       st.bucket[0], st.bucket[1], st.bucket[2], st.bucket[3], st.bucket[4], st.bucket[5]);
	printf("max stale         %" PRIu64 " ns\n", st.max_ns);
	printf("verdict           %s\n",
	       st.stale ? "ORDER VIOLATION OBSERVED" : "no violation observed");
	return 0;
}

/* ---------------- main ---------------- */

static void usage(const char *p)
{
	printf("usage: %s [-d dev] [-e eid] [-g gpu] [-s size] [-n iters] [-k slots]\n"
	       "          [-w win] [-p base_pa] [-m flag|cqe|neg-first|neg-order|blast]\n"
	       "  -s  每轮数据大小，4K 整数倍（默认 1M）\n"
	       "  -w  检查窗口 = HBM 缓冲区最后 W 字节，4K 整数倍（默认 4K）\n"
	       "  -p  HBM 缓冲区起始 PA；默认从 dmesg 的 GPU-TRACE 自动识别\n", p);
}

static int parse(int argc, char **argv, struct opts *o)
{
	int ch;

	o->dev = "udmac1d1e2";
	o->size = 1UL << 20;
	o->iters = 100000;
	o->slots = 16;
	o->win = PG;
	o->mode = M_FLAG;
	while ((ch = getopt(argc, argv, "d:e:g:s:n:k:w:p:m:h")) != -1) {
		switch (ch) {
		case 'd': o->dev = optarg; break;
		case 'e': o->eid = (uint32_t)strtoul(optarg, NULL, 0); break;
		case 'g': o->gpu = atoi(optarg); break;
		case 's': o->size = strtoull(optarg, NULL, 0); break;
		case 'n': o->iters = strtoull(optarg, NULL, 0); break;
		case 'k': o->slots = (uint32_t)strtoul(optarg, NULL, 0); break;
		case 'w': o->win = strtoull(optarg, NULL, 0); break;
		case 'p': o->base_pa = strtoull(optarg, NULL, 0); break;
		case 'm':
			for (o->mode = 0; o->mode <= M_BLAST; o->mode++)
				if (!strcmp(optarg, mode_name[o->mode]))
					break;
			if (o->mode > M_BLAST)
				return -1;
			break;
		default:
			return -1;
		}
	}
	if (!o->size || o->size % PG || !o->win || o->win % PG || o->win > o->size ||
	    o->slots < 2 || o->slots > 0xffff || o->size > 0xffffffffULL)
		return -1;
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
	printf("=== udma_order_test mode=%s dev=%s eid=%u gpu=%d size=0x%" PRIx64 " K=%u win=0x%"
	       PRIx64 " iters=%" PRIu64 " ===\n", mode_name[o.mode], o.dev, o.eid, o.gpu, o.size,
	       o.slots, o.win, o.iters);

	if (load_maca() != 0 || setup(&c, &o) != 0)
		goto out;
	if (o.mode != M_BLAST && open_window(&c, &o) != 0)
		goto out;
	if (run(&c, &o) == 0)
		ret = 0;
out:
	teardown(&c, &o);
	return ret;
}
