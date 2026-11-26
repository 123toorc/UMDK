/*
 * P0-1：GPU 敲 URMA 门铃
 *
 * use_gpu=0：CPU 敲门铃对照（原路径 Device-nGnRnE，会写门铃，今天会成功）。
 * use_gpu=1：
 *   1. DRAM 对照：分配并 mlock 一页系统内存，打印 pagemap PA，
 *      mcHostRegister 后让 GPU 写入 0xA5A5A5A5，CPU 读回。不碰门铃。
 *   2. 门铃 dry run：只打印地址并 mcHostRegister(IoMemory)，不写门铃。
 * use_gpu=2：门铃洪泛，用来在 hisi_ptt 里抓 GPU 发出的地址。由 GDA_DB_MODE 决定
 *      怎么碰门铃：none（默认，只写 filler，彩排整条链路），write，read。
 *      write 和 read 预期会挂死机器，需要 BMC 强制重启。
 * use_gpu=3：CPU 一次 snoopable 门铃对照。要求 udma.ko 以 db_mmap_normal_is=1
 *      加载（门铃页映射为 Normal Inner Shareable）。写一次门铃后预期挂死，
 *      FDM 出现 lsa_resv_unsupport_chi_req（与 GPU 入站失败同一条理论）。
 *
 * 用法：
 *   ./gda_doorbell_test [dev_name] [eid_idx] [use_gpu]
 * 建议 root 运行，否则 pagemap 的 PFN 和 /proc/iomem 都是 0。
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include "maca_bdf.h"
#include "udma_u_common.h"
#include "urma_api.h"

#ifndef UDMA_DOORBELL_OFFSET
#define UDMA_DOORBELL_OFFSET 0x80
#endif

#define UDMA_HW_DB_PAGE 0x1000

#define DB_PAGE_SIZE 4096
#define DB_PAGE_ALIGN_MASK (DB_PAGE_SIZE - 1)

#define MC_HOST_REGISTER_DEFAULT 0x0
#define MC_HOST_REGISTER_MAPPED 0x2
#define MC_HOST_REGISTER_IO_MEMORY 0x4

#define POLL_RETRY_BASELINE 200
#define POLL_RETRY_DOORBELL 500
#define POLL_BATCH 8
#define POLL_SLEEP_US 20000

#define WQE_DUMP_BYTES 32

#define DRAM_PATTERN 0xA5A5A5A5u
#define DRAM_SENTINEL 0xDEADBEEFu

#define DRAM_STREAM_BASE 0x5AA50000u
#define DRAM_STREAM_ITERS 1000000ul
#define DRAM_STREAM_POLL_NS 1000000000L

#define FLOOD_OUTER 200ul
#define FLOOD_INNER 10000ul
#define FLOOD_WARMUP_CHUNK 200000ul
#define FLOOD_WARMUP_CHUNKS 300ul
#define FLOOD_TRIGGER "/var/tmp/gda_flood_go"

extern int gpu_poke_dram(void *gpu_ptr, unsigned int value);
extern int gpu_stream_dram_start(void *gpu_ptr, unsigned int base, unsigned long iters);
extern int gpu_stream_dram_wait(void);
extern int gpu_flood_doorbell(void *db_ptr, void *dram_ptr, unsigned long outer,
			      unsigned long inner, int mode);

struct maca_ops {
	int (*set_device)(int);
	int (*host_register)(void *, size_t, unsigned int);
	int (*get_device_ptr)(void **, void *, unsigned int);
	int (*host_unregister)(void *);
};

struct loopback_ctx {
	urma_context_t *ctx;
	urma_jfce_t *jfce;
	urma_jfc_t *jfc;
	urma_jfr_t *jfr;
	urma_jetty_t *jetty;
	urma_target_jetty_t *tjetty;
	urma_target_seg_t *lseg;
	urma_target_seg_t *tseg;
	uint64_t *gbuf;
};

struct sq_layout {
	struct udma_u_jetty_queue *sq;
	uint32_t wqe_size;
	uint32_t depth;
	uint32_t src_slot;
	uint32_t dst_slot;
};

static void *g_mc;

static void *maca_sym(const char *name)
{
	void *p = dlsym(RTLD_DEFAULT, name);
	Dl_info di;

	if (!p && g_mc)
		p = dlsym(g_mc, name);
	if (!p) {
		fprintf(stderr, "  [warn] %s not found\n", name);
		return NULL;
	}
	if (dladdr(p, &di) && di.dli_fname)
		printf("  [sym] %-24s %p  from %s\n", name, p, di.dli_fname);
	return p;
}

static int setup_jetty(struct loopback_ctx *lb)
{
	urma_jfc_cfg_t jfc_cfg;
	urma_jfr_cfg_t jfr_cfg;
	urma_jetty_cfg_t jcfg;

	lb->jfce = urma_create_jfce(lb->ctx);
	if (!lb->jfce) {
		fprintf(stderr, "jfce\n");
		return -1;
	}

	memset(&jfc_cfg, 0, sizeof(jfc_cfg));
	jfc_cfg.depth = 512;
	jfc_cfg.jfce = lb->jfce;
	lb->jfc = urma_create_jfc(lb->ctx, &jfc_cfg);
	if (!lb->jfc) {
		fprintf(stderr, "jfc\n");
		return -1;
	}

	memset(&jfr_cfg, 0, sizeof(jfr_cfg));
	jfr_cfg.depth = 16;
	jfr_cfg.trans_mode = URMA_TM_RC;
	jfr_cfg.max_sge = 1;
	jfr_cfg.jfc = lb->jfc;
	lb->jfr = urma_create_jfr(lb->ctx, &jfr_cfg);
	if (!lb->jfr) {
		fprintf(stderr, "jfr\n");
		return -1;
	}

	memset(&jcfg, 0, sizeof(jcfg));
	jcfg.flag.bs.share_jfr = 1;
	jcfg.jfs_cfg.depth = 64;
	jcfg.jfs_cfg.trans_mode = URMA_TM_RC;
	jcfg.jfs_cfg.max_sge = 1;
	jcfg.jfs_cfg.max_rsge = 1;
	jcfg.jfs_cfg.rnr_retry = URMA_TYPICAL_RNR_RETRY;
	jcfg.jfs_cfg.err_timeout = URMA_TYPICAL_ERR_TIMEOUT;
	jcfg.jfs_cfg.jfc = lb->jfc;
	jcfg.shared.jfr = lb->jfr;
	jcfg.shared.jfc = lb->jfc;
	lb->jetty = urma_create_jetty(lb->ctx, &jcfg);
	if (!lb->jetty) {
		fprintf(stderr, "jetty\n");
		return -1;
	}
	printf("[jetty] id=%u\n", lb->jetty->jetty_id.id);
	return 0;
}

static int setup_loopback(struct loopback_ctx *lb)
{
	urma_seg_cfg_t scfg;
	urma_token_t token;
	urma_rjetty_t rjetty;
	urma_import_seg_flag_t iflag;

	lb->gbuf = aligned_alloc(4096, 4096);
	if (!lb->gbuf) {
		fprintf(stderr, "gbuf alloc\n");
		return -1;
	}
	memset(lb->gbuf, 0, 4096);

	memset(&scfg, 0, sizeof(scfg));
	scfg.va = (uint64_t)(uintptr_t)lb->gbuf;
	scfg.len = 4096;
	scfg.flag.bs.access = URMA_ACCESS_READ | URMA_ACCESS_WRITE;
	lb->lseg = urma_register_seg(lb->ctx, &scfg);
	if (!lb->lseg) {
		fprintf(stderr, "lseg\n");
		return -1;
	}

	memset(&token, 0, sizeof(token));
	memset(&rjetty, 0, sizeof(rjetty));
	rjetty.jetty_id = lb->jetty->jetty_id;
	rjetty.trans_mode = lb->jetty->jetty_cfg.jfs_cfg.trans_mode;
	rjetty.type = URMA_JETTY;
	rjetty.flag.bs.share_tp = 0;

	lb->tjetty = urma_import_jetty(lb->ctx, &rjetty, &token);
	if (!lb->tjetty) {
		fprintf(stderr, "import_jetty failed errno=%d\n", errno);
		return -1;
	}
	if (urma_bind_jetty(lb->jetty, lb->tjetty) != URMA_SUCCESS) {
		fprintf(stderr, "bind_jetty failed\n");
		return -1;
	}

	memset(&iflag, 0, sizeof(iflag));
	iflag.bs.mapping = URMA_SEG_MAPPED;
	iflag.bs.access = URMA_ACCESS_READ | URMA_ACCESS_WRITE;
	lb->tseg = urma_import_seg(lb->ctx, &lb->lseg->seg, &token, 0, iflag);
	if (!lb->tseg) {
		fprintf(stderr, "import_seg failed errno=%d\n", errno);
		return -1;
	}

	printf("[import] tjetty=%p tseg=%p (mva=0x%lx)\n", (void *)lb->tjetty, (void *)lb->tseg,
	       (unsigned long)lb->tseg->mva);
	return 0;
}

static void dump_sq_layout(const struct udma_u_jetty_queue *sq)
{
	printf("\n[SQ] qbuf=%p db.addr=%p doorbell=%p pi=%u ci=%u\n", sq->qbuf, sq->db.addr,
	       (void *)((char *)sq->db.addr + UDMA_DOORBELL_OFFSET), sq->pi, sq->ci);
	printf("[SQ] baseblk_shift=%u cnt=%u mask=0x%x sqe_bb_cnt=%u\n",
	       sq->baseblk_shift, sq->baseblk_cnt, sq->baseblk_mask, sq->sqe_bb_cnt);
}

static int poll_jfc(struct loopback_ctx *lb, int max_retry)
{
	urma_cr_t crs[POLL_BATCH];
	int got = 0;

	for (int i = 0; i < max_retry && got < 1; i++) {
		int n = urma_poll_jfc(lb->jfc, POLL_BATCH, crs);

		if (n > 0)
			got += n;
		else
			usleep(POLL_SLEEP_US);
	}
	return got;
}

static int post_baseline_write(struct loopback_ctx *lb, uint32_t *pi_src_slot)
{
	urma_sge_t src;
	urma_sge_t dst;
	urma_jfs_wr_t wr;
	urma_jfs_wr_t *bad = NULL;
	uint32_t pi_before;
	uint64_t base;
	int got;
	int rc;

	base = lb->tseg->mva ? lb->tseg->mva : lb->tseg->seg.ubva.va;

	memset(&src, 0, sizeof(src));
	memset(&dst, 0, sizeof(dst));
	src.addr = (uint64_t)(uintptr_t)&lb->gbuf[0];
	src.len = 8;
	src.tseg = lb->lseg;
	dst.addr = base + 16;
	dst.len = 8;
	dst.tseg = lb->tseg;

	memset(&wr, 0, sizeof(wr));
	wr.opcode = URMA_OPC_WRITE;
	wr.flag.bs.complete_enable = 1;
	wr.flag.bs.place_order = URMA_STRONG_ORDER;
	wr.tjetty = lb->tjetty;
	wr.user_ctx = 0x100;
	wr.rw.src.sge = &src;
	wr.rw.src.num_sge = 1;
	wr.rw.dst.sge = &dst;
	wr.rw.dst.num_sge = 1;

	pi_before = to_udma_u_jetty(lb->jetty)->sq.pi;
	rc = urma_post_jetty_send_wr(lb->jetty, &wr, &bad);
	printf("\n[baseline] post_write rc=%d  pi: %u -> %u\n", rc, pi_before,
	       to_udma_u_jetty(lb->jetty)->sq.pi);
	if (rc != 0) {
		fprintf(stderr, "post failed\n");
		return -1;
	}

	got = poll_jfc(lb, POLL_RETRY_BASELINE);
	printf("[baseline] CQE got=%d (expect >=1) -> %s\n", got,
	       got >= 1 ? "BASELINE OK" : "BASELINE FAIL");
	if (got < 1) {
		fprintf(stderr, "baseline write did not complete\n");
		return -1;
	}

	*pi_src_slot = pi_before;
	return 0;
}

static void copy_wqe_to_next_slot(struct loopback_ctx *lb, uint32_t pi_baseline,
				  struct sq_layout *lay)
{
	unsigned char *q;
	int wqe_idx;

	lay->sq = &to_udma_u_jetty(lb->jetty)->sq;
	lay->wqe_size = lay->sq->sqe_bb_cnt << lay->sq->baseblk_shift;
	lay->depth = lay->sq->baseblk_cnt / lay->sq->sqe_bb_cnt;
	lay->src_slot = pi_baseline % lay->depth;
	lay->dst_slot = lay->sq->pi % lay->depth;

	q = (unsigned char *)lay->sq->qbuf;
	memcpy(q + lay->dst_slot * lay->wqe_size, q + lay->src_slot * lay->wqe_size,
	       lay->wqe_size);

	printf("\n[wqe] size=%u depth=%u  copy slot %u -> %u\n", lay->wqe_size, lay->depth,
	       lay->src_slot, lay->dst_slot);
	printf("[wqe] first %dB of copied WQE:\n        ", WQE_DUMP_BYTES);

	wqe_idx = lay->dst_slot * lay->wqe_size;
	for (int i = 0; i < WQE_DUMP_BYTES; i++)
		printf("%02x%s", q[wqe_idx + i], (i % 16 == 15) ? "\n        " : " ");
	printf("\n");
}

static int ring_doorbell_cpu(struct udma_u_jetty_queue *sq, uint32_t pi)
{
	void *db = (void *)((char *)sq->db.addr + UDMA_DOORBELL_OFFSET);

	printf("[cpu] CPU writes doorbell pi=%u (control)\n", pi);
	*(volatile uint32_t *)db = pi;
	return 0;
}

static int read_db_mmap_normal_is(void)
{
	FILE *f = fopen("/sys/module/udma/parameters/db_mmap_normal_is", "r");
	char buf[32];
	int v = -1;

	if (!f)
		return -1;
	if (fgets(buf, sizeof(buf), f))
		v = atoi(buf);
	fclose(f);
	return v;
}

/*
 * One-shot CPU ring through the Normal Inner Shareable doorbell mapping.
 * Expect hang + BA lsa_resv_unsupport_chi_req if the snoop theory holds.
 */
static int ring_doorbell_cpu_snoop_once(struct udma_u_jetty_queue *sq, uint32_t pi)
{
	void *db = (void *)((char *)sq->db.addr + UDMA_DOORBELL_OFFSET);
	int param = read_db_mmap_normal_is();

	printf("\n========== CPU SNOOP DB: one store, expect hang ==========\n");
	if (param < 0) {
		fprintf(stderr,
			"[snoop-db] cannot read /sys/module/udma/parameters/db_mmap_normal_is\n"
			"[snoop-db] rebuild/apply udma-db-mmap-normal-is.patch and reload udma.ko\n");
		return -1;
	}
	if (param != 1) {
		fprintf(stderr,
			"[snoop-db] db_mmap_normal_is=%d (need 1). Remap still Device-nGnRnE.\n"
			"[snoop-db] sudo rmmod udma; sudo insmod udma.ko db_mmap_normal_is=1 ...\n"
			"[snoop-db] then re-run AFTER jetty/db mmap (param must be set before mmap).\n",
			param);
		return -1;
	}

	printf("[snoop-db] db_mmap_normal_is=1 (Normal Inner Shareable / MT_NORMAL|PTE_SHARED)\n");
	printf("[snoop-db] doorbell va=%p offset=0x%x pi=%u\n", db, UDMA_DOORBELL_OFFSET, pi);
	printf("[snoop-db] WARNING: if BA rejects snoopable CHI this store hangs the box;\n");
	printf("[snoop-db] look for FDM DEVICE_RAS_STATUS_3 bit2 lsa_resv_unsupport_chi_req\n");
	fflush(stdout);
	fflush(stderr);
	*(volatile uint32_t *)db = pi;
	/* If we return, the theory did not hold (or mapping was still Device). */
	printf("[snoop-db] store returned (unexpected if BA rejects snoopable)\n");
	return 0;
}

static int load_maca(struct maca_ops *ops)
{
	if (!dlsym(RTLD_DEFAULT, "mcHostRegister")) {
		g_mc = dlopen("libmcruntime.so", RTLD_NOW | RTLD_GLOBAL);
		if (!g_mc) {
			fprintf(stderr, "no libmcruntime: %s\n", dlerror());
			return -1;
		}
	}

	ops->set_device = (int (*)(int))maca_sym("mcSetDevice");
	ops->host_register =
		(int (*)(void *, size_t, unsigned int))maca_sym("mcHostRegister");
	ops->get_device_ptr =
		(int (*)(void **, void *, unsigned int))maca_sym("mcHostGetDevicePointer");
	ops->host_unregister = (int (*)(void *))maca_sym("mcHostUnregister");

	if (!ops->host_register || !ops->get_device_ptr) {
		fprintf(stderr, "missing mcHostRegister/mcHostGetDevicePointer\n");
		return -1;
	}
	return check_gpu_bdf();
}

static void print_maps_line(uintptr_t va)
{
	FILE *f = fopen("/proc/self/maps", "r");
	char line[512];
	unsigned long lo, hi;

	if (!f)
		return;
	while (fgets(line, sizeof(line), f)) {
		if (sscanf(line, "%lx-%lx", &lo, &hi) == 2 && va >= lo && va < hi) {
			printf("  [maps] %s", line);
			break;
		}
	}
	fclose(f);
}

static void print_iomem_ub(void)
{
	FILE *f = fopen("/proc/iomem", "r");
	char line[512];
	int n = 0;

	if (!f) {
		printf("  [iomem] cannot open /proc/iomem\n");
		return;
	}
	while (fgets(line, sizeof(line), f)) {
		if (strcasestr(line, "ub") || strcasestr(line, "udma")) {
			printf("  [iomem] %s", line);
			n++;
		}
	}
	fclose(f);
	if (!n)
		printf("  [iomem] no ub/udma lines\n");
	if (geteuid() != 0)
		printf("  [iomem] not root: addresses above are all zero\n");
}

/* 打印 VA 对应的物理地址。非 root 时内核把 PFN 清零。 */
static void print_pagemap_pa(void *va, size_t pg)
{
	uint64_t ent = 0;
	uint64_t vpn = (uint64_t)(uintptr_t)va / pg;
	uint64_t pfn;
	int fd;

	fd = open("/proc/self/pagemap", O_RDONLY);
	if (fd < 0) {
		printf("[dram] pagemap open failed errno=%d\n", errno);
		return;
	}
	if (pread(fd, &ent, sizeof(ent), (off_t)(vpn * 8)) != (ssize_t)sizeof(ent)) {
		printf("[dram] pagemap read failed errno=%d\n", errno);
		close(fd);
		return;
	}
	close(fd);

	printf("[dram] pagemap entry=0x%lx\n", (unsigned long)ent);
	if ((ent & (1ULL << 63)) == 0) {
		printf("[dram] page not present\n");
		return;
	}
	pfn = ent & ((1ULL << 55) - 1);
	if (pfn == 0) {
		printf("[dram] PFN is 0 (need root to read pagemap)\n");
		return;
	}
	printf("[dram] PA=0x%lx  topbit=%d\n", (unsigned long)(pfn * pg),
	       63 - __builtin_clzll(pfn * pg));
	printf("[dram] compare this PA with bpftrace follow_pfn pa= on the doorbell page\n");
}

/*
 * GPU 持续写同一个字，CPU 在 kernel 还在跑的时候轮询。
 *
 * 单次 8 字节的写在 PTT trace 里抓不到，这里把写打成一条流，顺带回答一个
 * 更根本的问题：synchronize 之前 CPU 就能看到值在变，说明 GPU 直接写主机
 * 内存；只有 synchronize 之后才变，说明 MACA 在显存里暂存、回拷不是 GPU 发
 * 出的上行写，那么此前"GPU 能写主机内存"的结论就不成立。
 */
static void dram_stream_phase(unsigned int *page, void *gpu_base)
{
	volatile unsigned int *w = (volatile unsigned int *)&page[0];
	unsigned int before, first = 0, last = 0, after, prev;
	unsigned long polls = 0, changes = 0;
	unsigned long iters = DRAM_STREAM_ITERS;
	struct timespec t0, now;
	const char *env;
	int r;

	env = getenv("GDA_STREAM_ITERS");
	if (env)
		iters = strtoul(env, NULL, 0);

	*w = 0;
	before = *w;
	printf("\n[stream] CPU polls page[0] while the GPU kernel writes it\n");
	printf("[stream] before launch word0=0x%08x iters=%lu\n", before, iters);
	fflush(stdout);

	r = gpu_stream_dram_start(gpu_base, DRAM_STREAM_BASE, iters);
	printf("[stream] launch rc=%d\n", r);
	fflush(stdout);
	if (r != 0)
		return;

	prev = before;
	clock_gettime(CLOCK_MONOTONIC, &t0);
	for (;;) {
		unsigned int v = *w;

		polls++;
		if (v != prev) {
			if (changes == 0)
				first = v;
			last = v;
			changes++;
			prev = v;
		}
		clock_gettime(CLOCK_MONOTONIC, &now);
		if ((now.tv_sec - t0.tv_sec) * 1000000000L +
		    (now.tv_nsec - t0.tv_nsec) > DRAM_STREAM_POLL_NS)
			break;
	}
	printf("[stream] during kernel: polls=%lu changes=%lu first=0x%08x last=0x%08x\n",
	       polls, changes, first, last);
	fflush(stdout);

	r = gpu_stream_dram_wait();
	after = *w;
	printf("[stream] after sync rc=%d word0=0x%08x\n", r, after);
	if (changes > 0)
		printf("[stream] VERDICT: value moved while the kernel ran -> GPU writes host DRAM directly\n");
	else
		printf("[stream] VERDICT: no change until sync -> the running kernel is not writing this host page\n");
	fflush(stdout);
}

/*
 * 自有 DRAM 页：GPU 写 pattern，CPU 读回。
 * 先用和门铃相同的 IoMemory(0x4)。失败再退回 Mapped(0x2)，两条路径的 rc 都打印。
 * 不访问门铃。
 */
static int dryrun_dram_gpu(struct maca_ops *ops)
{
	size_t pg = (size_t)sysconf(_SC_PAGESIZE);
	unsigned int *page;
	void *gpu_base = NULL;
	unsigned int cpu0, cpu1;
	unsigned int flags_used = 0;
	int r;

	printf("\n========== DRAM: GPU write to a private system page ==========\n");
	fflush(stdout);

	page = aligned_alloc(pg, pg);
	if (!page) {
		fprintf(stderr, "[dram] alloc failed\n");
		return -1;
	}
	memset(page, 0, pg);
	page[1] = DRAM_SENTINEL;
	if (mlock(page, pg) != 0)
		printf("[dram] mlock failed errno=%d (PA may still be readable)\n", errno);

	printf("[dram] host va=%p size=0x%zx\n", (void *)page, pg);
	print_maps_line((uintptr_t)page);
	print_pagemap_pa(page, pg);
	fflush(stdout);

	if (ops->set_device) {
		r = ops->set_device(0);
		printf("[dram] mcSetDevice(0) rc=%d\n", r);
	}

	printf("[dram] mcHostRegister flags=0x%x IoMemory\n", MC_HOST_REGISTER_IO_MEMORY);
	fflush(stdout);
	r = ops->host_register(page, pg, MC_HOST_REGISTER_IO_MEMORY);
	printf("[dram] IoMemory rc=%d\n", r);
	if (r == 0) {
		flags_used = MC_HOST_REGISTER_IO_MEMORY;
	} else {
		printf("[dram] IoMemory rejected on DRAM; retry flags=0x%x Mapped\n",
		       MC_HOST_REGISTER_MAPPED);
		fflush(stdout);
		r = ops->host_register(page, pg, MC_HOST_REGISTER_MAPPED);
		printf("[dram] Mapped rc=%d\n", r);
		if (r == 0)
			flags_used = MC_HOST_REGISTER_MAPPED;
	}
	if (r != 0) {
		printf("[dram] FAIL: host register\n");
		munlock(page, pg);
		free(page);
		return -1;
	}

	r = ops->get_device_ptr(&gpu_base, page, 0);
	printf("[dram] mcHostGetDevicePointer rc=%d gpu_base=%p flags=0x%x\n", r, gpu_base,
	       flags_used);
	fflush(stdout);
	if (r != 0 || !gpu_base) {
		if (ops->host_unregister)
			(void)ops->host_unregister(page);
		munlock(page, pg);
		free(page);
		return -1;
	}

	r = gpu_poke_dram(gpu_base, DRAM_PATTERN);
	printf("[dram] gpu_poke_dram rc=%d\n", r);
	cpu0 = *(volatile unsigned int *)&page[0];
	cpu1 = *(volatile unsigned int *)&page[1];
	printf("[dram] cpu read word0=0x%08x (expect 0x%08x) word1=0x%08x (gpu readback, sentinel was 0x%08x)\n",
	       cpu0, DRAM_PATTERN, cpu1, DRAM_SENTINEL);
	if (r == 0 && cpu0 == DRAM_PATTERN)
		printf("[dram] PASS: GPU store visible to CPU\n");
	else
		printf("[dram] FAIL: CPU did not observe the GPU store\n");
	printf("[dram] flags=0x%x. IoMemory means same flag as the doorbell; Mapped is the ordinary pin path.\n",
	       flags_used);
	fflush(stdout);

	dram_stream_phase(page, gpu_base);

	if (ops->host_unregister) {
		int ur = ops->host_unregister(page);

		printf("[dram] mcHostUnregister rc=%d\n", ur);
	}
	munlock(page, pg);
	free(page);
	printf("========== DRAM done ==========\n");
	fflush(stdout);
	return (r == 0 && cpu0 == DRAM_PATTERN) ? 0 : -1;
}

static int dryrun_doorbell_gpu(struct maca_ops *ops, struct loopback_ctx *lb)
{
	struct udma_u_jetty_queue *sq = &to_udma_u_jetty(lb->jetty)->sq;
	uint32_t jid = sq->db.id;
	size_t os_pg = (size_t)sysconf(_SC_PAGESIZE);
	uintptr_t db_va = (uintptr_t)sq->db.addr;
	uintptr_t map_base = db_va & ~(uintptr_t)(os_pg - 1);
	uintptr_t reg_va = db_va + UDMA_DOORBELL_OFFSET;
	uint64_t hw_pg_off = (uint64_t)(jid + 1) * UDMA_HW_DB_PAGE;
	uint64_t pa_reg_off = hw_pg_off + UDMA_DOORBELL_OFFSET;
	uint64_t pa_map_off = hw_pg_off & ~(uint64_t)(os_pg - 1);
	uintptr_t old_page = db_va & ~(uintptr_t)DB_PAGE_ALIGN_MASK;
	void *gpu_base = NULL;
	uintptr_t gpu_db;
	int r;

	printf("\n========== DRY RUN: addresses only, NO doorbell write ==========\n");
	printf("[cpu] os page size          = 0x%zx\n", os_pg);
	printf("[cpu] jetty id (sq->db.id)  = %u  (jetty_id.id=%u)\n", jid,
	       lb->jetty->jetty_id.id);
	printf("[cpu] sq->db.addr           = 0x%lx\n", (unsigned long)db_va);
	printf("[cpu] mmap base (os-aligned)= 0x%lx  in-page off = 0x%lx\n",
	       (unsigned long)map_base, (unsigned long)(db_va - map_base));
	printf("[cpu] doorbell reg VA       = 0x%lx  (= mmap base + 0x%lx)\n",
	       (unsigned long)reg_va, (unsigned long)(reg_va - map_base));
	printf("[cpu] old code registered   = 0x%lx size 0x%x (%s os page)\n",
	       (unsigned long)old_page, DB_PAGE_SIZE,
	       old_page == map_base && (size_t)DB_PAGE_SIZE == os_pg ? "== whole" : "!= whole");
	print_maps_line(db_va);

	printf("\n[pa ] B = db_base = UDMA register window start PA\n");
	printf("[pa ]   (get it from kernel dev_info in udma_mmap_jetty_dsqe, or /proc/iomem)\n");
	printf("[pa ] expected doorbell reg PA  = B + 0x%lx  ((id+1)*0x1000 + 0x80)\n",
	       (unsigned long)pa_reg_off);
	printf("[pa ] expected PA of mmap base  = B + 0x%lx  (if B is os-page aligned)\n",
	       (unsigned long)pa_map_off);
	print_iomem_ub();

	if (ops->set_device) {
		r = ops->set_device(0);
		printf("\n[gpu] mcSetDevice(0) rc=%d\n", r);
	}

	printf("[gpu] mcHostRegister(va=0x%lx, size=0x%zx, flags=0x%x IoMemory) ...\n",
	       (unsigned long)map_base, os_pg, MC_HOST_REGISTER_IO_MEMORY);
	fflush(stdout);
	r = ops->host_register((void *)map_base, os_pg, MC_HOST_REGISTER_IO_MEMORY);
	printf("[gpu] mcHostRegister rc=%d\n", r);
	if (r != 0)
		return -1;

	r = ops->get_device_ptr(&gpu_base, (void *)map_base, 0);
	printf("[gpu] mcHostGetDevicePointer rc=%d gpu_base=%p\n", r, gpu_base);
	if (r == 0 && gpu_base) {
		gpu_db = (uintptr_t)gpu_base + (reg_va - map_base);
		printf("[gpu] gpu doorbell VA       = 0x%lx  (gpu_base + 0x%lx)  [NOT written]\n",
		       (unsigned long)gpu_db, (unsigned long)(reg_va - map_base));
		printf("[gpu] low 21 bits host=0x%lx gpu=0x%lx\n",
		       (unsigned long)(map_base & 0x1fffff),
		       (unsigned long)((uintptr_t)gpu_base & 0x1fffff));
	}

	if (ops->host_unregister) {
		r = ops->host_unregister((void *)map_base);
		printf("[gpu] mcHostUnregister rc=%d\n", r);
	}
	printf("========== DRY RUN done: exiting without touching doorbell ==========\n");
	fflush(stdout);
	return 0;
}

/*
 * use_gpu=2：真的敲门铃，并且要在机器挂掉之前把 TLP 留在盘上。
 *
 * 这一步预期会让机器死掉，需要 BMC 强制重启。用 ptt_doorbell_capture.sh 跑：
 * hisi_ptt 的 AUX 最小 16M，落盘有约 8M 的滞后，脚本里写了怎么应对。
 */
static void flood_doorbell_gpu(struct maca_ops *ops, struct loopback_ctx *lb)
{
	struct udma_u_jetty_queue *sq = &to_udma_u_jetty(lb->jetty)->sq;
	size_t os_pg = (size_t)sysconf(_SC_PAGESIZE);
	uintptr_t db_va = (uintptr_t)sq->db.addr;
	uintptr_t map_base = db_va & ~(uintptr_t)(os_pg - 1);
	uintptr_t reg_off = db_va + UDMA_DOORBELL_OFFSET - map_base;
	unsigned long outer = FLOOD_OUTER, inner = FLOOD_INNER;
	static const char *const db_mode_name[] = { "none", "write", "read" };
	unsigned long chunk = 0;
	struct timespec t0, t1;
	int mode;
	void *db_gpu = NULL, *dram_gpu = NULL;
	const char *trigger;
	unsigned int *dram;
	const char *env;
	int r;

	env = getenv("GDA_FLOOD_OUTER");
	if (env)
		outer = strtoul(env, NULL, 0);
	env = getenv("GDA_FLOOD_INNER");
	if (env)
		inner = strtoul(env, NULL, 0);
	env = getenv("GDA_DB_MODE");
	if (!env || !strcmp(env, "none")) {
		mode = 0;
	} else if (!strcmp(env, "write")) {
		mode = 1;
	} else if (!strcmp(env, "read")) {
		mode = 2;
	} else {
		printf("[flood] abort: GDA_DB_MODE=%s, want none|write|read\n", env);
		return;
	}

	printf("\n========== FLOOD: GDA_DB_MODE=%s (%s) ==========\n",
	       db_mode_name[mode],
	       mode ? "REALLY touches the doorbell, expect a hang" :
		      "rehearsal, doorbell is never touched");

	if (ops->set_device)
		(void)ops->set_device(0);

	/* 夹在门铃之间的 DRAM 页，负责把 PTT 缓冲持续推出去 */
	dram = aligned_alloc(os_pg, os_pg);
	if (!dram) {
		printf("[flood] abort: anchor alloc failed\n");
		return;
	}
	memset(dram, 0, os_pg);
	(void)mlock(dram, os_pg);
	printf("[flood] filler page va=%p\n", (void *)dram);
	print_pagemap_pa(dram, os_pg);
	r = ops->host_register(dram, os_pg, MC_HOST_REGISTER_MAPPED);
	printf("[flood] filler mcHostRegister(Mapped) rc=%d\n", r);
	if (r != 0)
		return;
	r = ops->get_device_ptr(&dram_gpu, dram, 0);
	printf("[flood] filler gpu_ptr=%p rc=%d\n", dram_gpu, r);
	if (r != 0 || !dram_gpu)
		return;

	/*
	 * GDA_TARGET_PA 把门铃换成任意物理页，用来打地址空洞之类的对照目标。
	 * 只做 mmap 不做访问：CPU 碰空洞本身就可能 SError。
	 */
	env = getenv("GDA_TARGET_PA");
	if (env && *env) {
		uint64_t pa = strtoull(env, NULL, 0) & ~(uint64_t)(os_pg - 1);
		int fd = open("/dev/mem", O_RDWR | O_SYNC);
		void *va;

		if (fd < 0) {
			printf("[flood] abort: open /dev/mem: %s\n", strerror(errno));
			return;
		}
		va = mmap(NULL, os_pg, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)pa);
		close(fd);
		if (va == MAP_FAILED) {
			printf("[flood] abort: mmap /dev/mem @0x%lx: %s\n",
			       (unsigned long)pa, strerror(errno));
			return;
		}
		map_base = (uintptr_t)va;
		reg_off = strtoull(env, NULL, 0) & (os_pg - 1) & ~(uint64_t)3;
		printf("[flood] TARGET OVERRIDE: not the doorbell\n");
		printf("[flood] target PA = 0x%lx (page 0x%lx + 0x%lx), host va=%p\n",
		       (unsigned long)(pa + reg_off), (unsigned long)pa,
		       (unsigned long)reg_off, va);
	} else {
		printf("[flood] doorbell host va=0x%lx map_base=0x%lx off=0x%lx\n",
		       (unsigned long)db_va, (unsigned long)map_base,
		       (unsigned long)reg_off);
		printf("[flood] expected doorbell PA = B + 0x%lx\n",
		       (unsigned long)((uint64_t)(sq->db.id + 1) * UDMA_HW_DB_PAGE +
				       UDMA_DOORBELL_OFFSET));
	}
	print_iomem_ub();

	r = ops->host_register((void *)map_base, os_pg, MC_HOST_REGISTER_IO_MEMORY);
	printf("[flood] doorbell mcHostRegister(IoMemory) rc=%d\n", r);
	if (r != 0)
		return;
	r = ops->get_device_ptr(&db_gpu, (void *)map_base, 0);
	printf("[flood] doorbell gpu_base=%p rc=%d\n", db_gpu, r);
	if (r != 0 || !db_gpu)
		return;

	printf("[flood] doorbell gpu va = 0x%lx\n",
	       (unsigned long)((uintptr_t)db_gpu + reg_off));
	printf("[flood] outer=%lu inner=%lu\n", outer, inner);

	/*
	 * 预热。先只写 filler 页，等外面确认 perf 真的在往盘上写了，再放行。
	 * 没有这一步就只能赌：万一采集链路没在增量落盘，门铃那几条 TLP 会跟着
	 * 机器一起消失，而代价是一次 BMC 重启。
	 */
	trigger = getenv("GDA_FLOOD_TRIGGER");
	if (!trigger)
		trigger = FLOOD_TRIGGER;
	printf("[flood] warm-up: filler writes only, waiting for %s\n", trigger);
	fflush(stdout);
	for (chunk = 0; chunk < FLOOD_WARMUP_CHUNKS; chunk++) {
		if (access(trigger, F_OK) == 0)
			break;
		if (gpu_stream_dram_start(dram_gpu, DRAM_STREAM_BASE,
					  FLOOD_WARMUP_CHUNK) != 0 || gpu_stream_dram_wait() != 0)
			return;
	}
	printf("[flood] warm-up ended after %lu chunks, trigger %s\n", chunk,
	       access(trigger, F_OK) == 0 ? "seen" : "NOT seen (timeout)");
	if (access(trigger, F_OK) != 0)
		return;

	printf("[flood] ==== GPU ABOUT TO %s THE DOORBELL ====\n",
	       mode == 1 ? "WRITE" : mode == 2 ? "READ" : "SKIP");
	fflush(stdout);
	sync();

	/* read 模式把读回的值写进 dram[1]，哨兵没被改掉说明一次读都没回来 */
	((volatile unsigned int *)dram)[1] = 0xDEADBEEFu;
	clock_gettime(CLOCK_MONOTONIC, &t0);
	r = gpu_flood_doorbell((void *)((uintptr_t)db_gpu + reg_off), dram_gpu,
			       outer, inner, mode);
	printf("[flood] launch rc=%d\n", r);
	fflush(stdout);
	if (r != 0 || gpu_stream_dram_wait() != 0) {
		fflush(stdout);
		_exit(1);
	}
	clock_gettime(CLOCK_MONOTONIC, &t1);

	printf("[flood] kernel took %.3f ms for %lu target accesses\n",
	       (t1.tv_sec - t0.tv_sec) * 1e3 + (t1.tv_nsec - t0.tv_nsec) / 1e6,
	       mode ? outer : 0ul);
	printf("[flood] read-back dram[1] = 0x%08x%s\n",
	       ((volatile unsigned int *)dram)[1],
	       ((volatile unsigned int *)dram)[1] == 0xDEADBEEFu ? " (sentinel, untouched)" : "");
	printf("[flood] ==== SURVIVED ====\n");
	fflush(stdout);
	sync();

	/*
	 * 不做清理直接退出。正常退出路径会去碰已经挂掉的驱动，进程卡住的话
	 * perf 不会停，缓冲里最后那一截就永远到不了盘上。
	 */
	_exit(0);
}

static void teardown_urma(struct loopback_ctx *lb)
{
	if (lb->tseg)
		(void)urma_unimport_seg(lb->tseg);
	if (lb->tjetty)
		(void)urma_unimport_jetty(lb->tjetty);
	if (lb->ctx)
		(void)urma_delete_context(lb->ctx);
	(void)urma_uninit();
	free(lb->gbuf);
}

static int setup_urma(struct loopback_ctx *lb, const char *dev_name, uint32_t eid_idx)
{
	urma_device_t *dev;

	if (urma_init(NULL) != URMA_SUCCESS) {
		fprintf(stderr, "urma_init failed\n");
		return -1;
	}

	dev = urma_get_device_by_name((char *)dev_name);
	if (!dev) {
		fprintf(stderr, "no dev\n");
		return -1;
	}

	lb->ctx = urma_create_context(dev, eid_idx);
	if (!lb->ctx) {
		fprintf(stderr, "no ctx\n");
		return -1;
	}

	if (setup_jetty(lb) != 0)
		return -1;
	if (setup_loopback(lb) != 0)
		return -1;

	dump_sq_layout(&to_udma_u_jetty(lb->jetty)->sq);
	return 0;
}

static int report_result(int got)
{
	printf("\n[result] CQE after CPU doorbell: got=%d\n", got);
	if (got >= 1) {
		printf("\n*** P0-1 PASS: CPU 敲门铃成功驱动网卡 ***\n");
		return 0;
	}
	printf("\n*** P0-1 FAIL: CPU 敲门铃未产生 CQE ***\n");
	return 1;
}

int main(int argc, char **argv)
{
	struct loopback_ctx lb;
	struct maca_ops ops;
	struct sq_layout lay;
	const char *dev_name = (argc > 1) ? argv[1] : "udmac1d1e2";
	uint32_t eid_idx = (argc > 2) ? (uint32_t)atoi(argv[2]) : 0;
	int use_gpu = (argc > 3) ? atoi(argv[3]) : 0;
	uint32_t pi_baseline = 0;
	uint32_t new_pi;
	int got;
	int ret;

	printf("=== P0-1: GPU knocks URMA doorbell (%s) ===\n",
	       use_gpu == 3 ? "CPU SNOOP DB one-shot (expect hang)" :
	       use_gpu == 2 ? "FLOOD, see GDA_DB_MODE" :
	       use_gpu ? "GPU DRY RUN + DRAM poke, no doorbell write" : "CPU control");
	printf("dev=%s eid_idx=%u use_gpu=%d\n\n", dev_name, eid_idx, use_gpu);

	memset(&lb, 0, sizeof(lb));
	memset(&ops, 0, sizeof(ops));
	ret = 1;

	if (setup_urma(&lb, dev_name, eid_idx) != 0)
		goto out;

	if (use_gpu == 2) {
		if (load_maca(&ops) == 0)
			flood_doorbell_gpu(&ops, &lb);
		ret = 1;
		goto out;
	}

	if (use_gpu == 1) {
		int dram_ok = 0;
		int db_ok = 0;

		if (load_maca(&ops) == 0) {
			dram_ok = dryrun_dram_gpu(&ops) == 0;
			db_ok = dryrun_doorbell_gpu(&ops, &lb) == 0;
		}
		ret = (dram_ok && db_ok) ? 0 : 1;
		goto out;
	}

	if (post_baseline_write(&lb, &pi_baseline) != 0)
		goto out;
	copy_wqe_to_next_slot(&lb, pi_baseline, &lay);

	new_pi = lay.sq->pi + 1;

	if (use_gpu == 3) {
		ret = ring_doorbell_cpu_snoop_once(lay.sq, new_pi) == 0 ? 0 : 1;
		/* Do not poll: hang is the expected outcome when the theory holds. */
		goto out;
	}

	(void)ring_doorbell_cpu(lay.sq, new_pi);

	got = poll_jfc(&lb, POLL_RETRY_DOORBELL);
	ret = report_result(got);

out:
	teardown_urma(&lb);
	return ret;
}
