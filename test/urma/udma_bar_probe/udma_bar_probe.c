/*
 * udma_bar_probe：用 URMA 环回让 UDMA 去读写一个指定物理地址，比如另一个
 * socket 上 PCIe 设备的高位 BAR（0x800020800000），而不是 GPU 显存或门铃。
 *
 * 和 gda_doorbell 方向相反：那边是 GPU（PCIe 入站）去打 UB 侧的门铃，这里是
 * UDMA（UB 侧发起）去打 PCIe 侧的 BAR。两边对照，看路由是不是只坏一个方向。
 *
 * 目标 PA 靠 udma_pa_bridge.ko 注册成 seg：程序把 bridge 的 target_pa 设成
 * 目标，临时把 udma 的 gpu_vendor 切到 nvidia（bridge 占的槽位），用
 * is_gpu_seg=1 注册一段保留的 VA，UMMU 就把这段 VA 映射到目标 PA。注册完立刻
 * 把 target_pa 清零、gpu_vendor 切回去。
 *
 *   -o none   默认。只注册、不访问，机器不会挂（彩排）
 *   -o write  UDMA WRITE：DDR 源 -> 目标 PA
 *   -o read   UDMA READ：目标 PA -> DDR，打印读回的值
 *   -c        正对照：目标换成自己的一页 DRAM（pagemap 取 PA），写/读完由 CPU
 *             核对内容，证明 bridge 这条注册链路本身是对的
 *
 * 不带 -c 时，落在 /proc/iomem “System RAM” 里的 PA 一律拒绝。
 */
#define _GNU_SOURCE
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

#define PG 4096UL
#define WAIT_TIMEOUT_NS 2000000000ULL
#define SRC_TAG 0xB0A0000000000000ULL
#define CTRL_TAG 0xC0C0000000000000ULL
#define FILL 0x5A5A5A5A5A5A5A5AULL

#define BRIDGE_PARAM "/sys/module/udma_pa_bridge/parameters/"
#define VENDOR_PARAM "/sys/module/udma/parameters/gpu_vendor"

enum op { OP_NONE, OP_WRITE, OP_READ };
static const char *op_name[] = { "none", "write", "read" };

struct opts {
	const char *dev;
	uint32_t eid;
	uint64_t pa;
	uint64_t len;
	enum op op;
	int ctrl;
};

struct ctx {
	urma_context_t *uctx;
	urma_jfc_t *jfc;
	urma_jfr_t *jfr;
	urma_jetty_t *jetty;
	urma_target_jetty_t *tjetty;
	urma_token_id_t *tid;

	uint64_t *src;          /* DDR，WRITE 的源 */
	uint64_t *rbuf;         /* DDR，READ 的目的 */
	uint64_t *ctrl_page;    /* -c 时目标 PA 背后的那页 DRAM */
	void *va;               /* 保留的 VA，seg 注册在这里 */
	uint64_t map_len;
	uint64_t off;           /* 目标 PA 在页内的偏移 */
	urma_target_seg_t *src_seg, *rbuf_seg, *tgt_seg, *tgt_tseg;
	char old_vendor[32];
};

static uint64_t now_ns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC_RAW, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ULL + ts.tv_nsec;
}

/* ---------------- sysfs 参数 ---------------- */

static int write_param(const char *path, const char *val)
{
	int fd = open(path, O_WRONLY);
	ssize_t n;

	if (fd < 0) {
		fprintf(stderr, "open %s: %s\n", path, strerror(errno));
		return -1;
	}
	n = write(fd, val, strlen(val));
	close(fd);
	if (n != (ssize_t)strlen(val)) {
		fprintf(stderr, "write %s=%s: %s\n", path, val, strerror(errno));
		return -1;
	}
	return 0;
}

static int read_param(const char *path, char *buf, size_t n)
{
	FILE *f = fopen(path, "r");

	if (!f || !fgets(buf, (int)n, f)) {
		fprintf(stderr, "read %s: %s\n", path, strerror(errno));
		if (f)
			fclose(f);
		return -1;
	}
	fclose(f);
	buf[strcspn(buf, "\n")] = 0;
	return 0;
}

static int arm_bridge(uint64_t pa, uint64_t len)
{
	char v[32];

	snprintf(v, sizeof(v), "0x%" PRIx64, len);
	if (write_param(BRIDGE_PARAM "target_len", v))
		return -1;
	snprintf(v, sizeof(v), "0x%" PRIx64, pa);
	return write_param(BRIDGE_PARAM "target_pa", v);
}

static void disarm_bridge(struct ctx *c)
{
	write_param(BRIDGE_PARAM "target_pa", "0");
	if (c->old_vendor[0])
		write_param(VENDOR_PARAM, c->old_vendor);
}

/* ---------------- 地址检查 ---------------- */

static uint64_t pagemap_pa(void *va)
{
	uint64_t e = 0;
	int fd = open("/proc/self/pagemap", O_RDONLY);

	if (fd < 0)
		return 0;
	if (pread(fd, &e, sizeof(e), (off_t)((uintptr_t)va / PG) * 8) != sizeof(e))
		e = 0;
	close(fd);
	if (!(e >> 63) || !(e & ((1ULL << 55) - 1)))
		return 0;
	return (e & ((1ULL << 55) - 1)) * PG + ((uintptr_t)va & (PG - 1));
}

/* 打印覆盖 [pa, pa+len) 的 /proc/iomem 条目；返回是否碰到 System RAM。 */
static int iomem_report(uint64_t pa, uint64_t len)
{
	FILE *f = fopen("/proc/iomem", "r");
	char line[256];
	int ram = 0, any = 0;

	if (!f)
		return -1;
	while (fgets(line, sizeof(line), f)) {
		uint64_t s, e;

		if (sscanf(line, " %" SCNx64 "-%" SCNx64, &s, &e) != 2 || (!s && !e))
			continue;
		if (s <= pa + len - 1 && pa <= e) {
			printf("[iomem] %s", line);
			any = 1;
			if (strstr(line, "System RAM"))
				ram = 1;
		}
	}
	fclose(f);
	if (!any)
		printf("[iomem] no entry covers 0x%" PRIx64 " (hole)\n", pa);
	return ram;
}

/* ---------------- URMA ---------------- */

static urma_target_seg_t *reg_seg(struct ctx *c, void *va, uint64_t len, int gpu)
{
	urma_seg_cfg_t cfg;

	memset(&cfg, 0, sizeof(cfg));
	cfg.va = (uint64_t)(uintptr_t)va;
	cfg.len = len;
	cfg.flag.bs.token_policy = URMA_TOKEN_NONE;
	cfg.flag.bs.cacheable = URMA_NON_CACHEABLE;
	cfg.flag.bs.access = URMA_ACCESS_READ | URMA_ACCESS_WRITE;
	if (gpu) {
		cfg.token_id = c->tid;
		cfg.flag.bs.token_id_valid = URMA_TOKEN_ID_VALID;
	}
	cfg.is_gpu_seg = gpu ? 1 : 0;
	return urma_register_seg(c->uctx, &cfg);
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
	jfc_cfg.depth = 64;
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
	jcfg.jfs_cfg.depth = 16;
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

static int register_target(struct ctx *c, const struct opts *o, uint64_t map_pa)
{
	if (read_param(VENDOR_PARAM, c->old_vendor, sizeof(c->old_vendor)) ||
	    write_param(VENDOR_PARAM, "nvidia") || arm_bridge(map_pa, c->map_len)) {
		fprintf(stderr, "bridge not ready: insmod udma_pa_bridge.ko first (needs udma.ko with gpu_vendor)\n");
		disarm_bridge(c);
		return -1;
	}
	c->tgt_seg = reg_seg(c, c->va, c->map_len, 1);
	disarm_bridge(c);
	if (!c->tgt_seg) {
		fprintf(stderr, "register target seg failed, see: dmesg | grep -E 'udma_pa_bridge|GPU' | tail\n");
		return -1;
	}
	c->tgt_tseg = import_self(c, c->tgt_seg);
	if (!c->tgt_tseg) {
		fprintf(stderr, "import target seg failed\n");
		return -1;
	}
	printf("[seg ] target PA 0x%" PRIx64 " (+0x%" PRIx64 ") len 0x%" PRIx64
	       " registered at va %p, tseg base 0x%" PRIx64 "\n",
	       map_pa, c->off, c->map_len, c->va, tseg_base(c->tgt_tseg));
	printf("[seg ] confirm: dmesg | grep 'udma_pa_bridge: pin OK' | tail -1\n");
	return 0;
}

static int setup(struct ctx *c, const struct opts *o)
{
	urma_device_t *dev;
	uint64_t map_pa;

	c->off = o->pa & (PG - 1);
	map_pa = o->pa - c->off;
	c->map_len = (c->off + o->len + PG - 1) & ~(PG - 1);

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

	c->src = aligned_alloc(PG, c->map_len);
	c->rbuf = aligned_alloc(PG, c->map_len);
	if (!c->src || !c->rbuf)
		return -1;
	for (uint64_t w = 0; w < c->map_len / 8; w++) {
		c->src[w] = SRC_TAG | w;
		c->rbuf[w] = FILL;
	}

	c->va = mmap(NULL, c->map_len, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
	if (c->va == MAP_FAILED) {
		c->va = NULL;
		return -1;
	}

	c->tid = urma_alloc_token_id(c->uctx);
	if (!c->tid) {
		fprintf(stderr, "urma_alloc_token_id failed\n");
		return -1;
	}
	c->src_seg = reg_seg(c, c->src, c->map_len, 0);
	c->rbuf_seg = reg_seg(c, c->rbuf, c->map_len, 0);
	if (!c->src_seg || !c->rbuf_seg) {
		fprintf(stderr, "register DDR seg failed\n");
		return -1;
	}
	return register_target(c, o, map_pa);
}

static void teardown(struct ctx *c)
{
	if (c->tgt_tseg)
		urma_unimport_seg(c->tgt_tseg);
	if (c->tgt_seg)
		urma_unregister_seg(c->tgt_seg);
	if (c->rbuf_seg)
		urma_unregister_seg(c->rbuf_seg);
	if (c->src_seg)
		urma_unregister_seg(c->src_seg);
	if (c->tid)
		urma_free_token_id(c->tid);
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
	if (c->va)
		munmap(c->va, c->map_len);
	free(c->src);
	free(c->rbuf);
}

/* ---------------- 访问 ---------------- */

static int post_one(struct ctx *c, const struct opts *o)
{
	urma_jfs_wr_t wr, *bad = NULL;
	urma_sge_t local, remote;
	uint64_t tgt = tseg_base(c->tgt_tseg) + c->off;

	memset(&wr, 0, sizeof(wr));
	memset(&local, 0, sizeof(local));
	memset(&remote, 0, sizeof(remote));
	remote.addr = tgt;
	remote.len = (uint32_t)o->len;
	remote.tseg = c->tgt_tseg;
	local.len = (uint32_t)o->len;
	wr.flag.bs.complete_enable = 1;
	wr.tjetty = c->tjetty;
	wr.rw.src.num_sge = 1;
	wr.rw.dst.num_sge = 1;
	if (o->op == OP_WRITE) {
		local.addr = (uint64_t)(uintptr_t)c->src;
		local.tseg = c->src_seg;
		wr.opcode = URMA_OPC_WRITE;
		wr.rw.src.sge = &local;
		wr.rw.dst.sge = &remote;
	} else {
		local.addr = (uint64_t)(uintptr_t)c->rbuf;
		local.tseg = c->rbuf_seg;
		wr.opcode = URMA_OPC_READ;
		wr.rw.src.sge = &remote;
		wr.rw.dst.sge = &local;
	}
	return urma_post_jetty_send_wr(c->jetty, &wr, &bad);
}

/* 返回 CQE 状态；-1 表示 2 秒内没有 CQE。 */
static int wait_cqe(struct ctx *c, uint64_t *ns)
{
	uint64_t t0 = now_ns();
	urma_cr_t cr;

	for (;;) {
		int n = urma_poll_jfc(c->jfc, 1, &cr);

		*ns = now_ns() - t0;
		if (n > 0)
			return (int)cr.status;
		if (n < 0 || *ns > WAIT_TIMEOUT_NS)
			return -1;
	}
}

static int check_ctrl(struct ctx *c, const struct opts *o)
{
	const volatile uint64_t *page = (const volatile uint64_t *)((char *)c->ctrl_page + c->off);
	const uint64_t *rd = (const uint64_t *)((char *)c->rbuf);
	uint64_t bad = 0, first = ~0ULL;

	for (uint64_t w = 0; w < o->len / 8; w++) {
		uint64_t want = o->op == OP_WRITE ? c->src[w] : (CTRL_TAG | w);
		uint64_t got = o->op == OP_WRITE ? page[w] : rd[w];

		if (got != want) {
			if (!bad)
				first = w;
			bad++;
		}
	}
	if (bad) {
		printf("[ctrl] FAIL: %" PRIu64 " of %" PRIu64 " words wrong, first at word %" PRIu64 "\n",
		       bad, o->len / 8, first);
		return -1;
	}
	printf("[ctrl] PASS: UDMA %s through the bridge seg hit the DRAM page at the given PA\n",
	       op_name[o->op]);
	return 0;
}

static int run(struct ctx *c, const struct opts *o)
{
	uint64_t ns = 0;
	int st;

	printf("[op  ] UDMA %s 0x%" PRIx64 " bytes %s PA 0x%" PRIx64 "\n", op_name[o->op], o->len,
	       o->op == OP_WRITE ? "to" : "from", o->pa);
	fflush(stdout);
	sync();
	if (post_one(c, o) != 0) {
		fprintf(stderr, "post failed\n");
		return -1;
	}
	st = wait_cqe(c, &ns);
	if (st < 0) {
		printf("[op  ] NO CQE within %llu ms\n", WAIT_TIMEOUT_NS / 1000000);
		return -1;
	}
	printf("[op  ] CQE status=%d (%s) after %" PRIu64 " ns\n", st,
	       st == URMA_CR_SUCCESS ? "success" : "error", ns);
	if (o->op == OP_READ)
		printf("[op  ] read-back: 0x%016" PRIx64 " 0x%016" PRIx64 " 0x%016" PRIx64
		       " 0x%016" PRIx64 "%s\n", c->rbuf[0], c->rbuf[1], c->rbuf[2], c->rbuf[3],
		       c->rbuf[0] == FILL ? "  (untouched fill, nothing landed)" : "");
	if (st != URMA_CR_SUCCESS)
		return -1;
	return o->ctrl ? check_ctrl(c, o) : 0;
}

/* ---------------- main ---------------- */

static void usage(const char *p)
{
	printf("usage: %s [-d dev] [-e eid] -p pa [-l len] [-o none|write|read]\n"
	       "       %s [-d dev] [-e eid] -c [-l len] -o write|read\n"
	       "  -p  target PA (outside System RAM)\n"
	       "  -l  bytes, multiple of 8, at most 4096 (default 8)\n"
	       "  -o  none = register only (default)\n"
	       "  -c  positive control on our own DRAM page instead of -p\n", p, p);
}

static int parse(int argc, char **argv, struct opts *o)
{
	int ch;

	o->dev = "udmac1d1e2";
	o->len = 8;
	while ((ch = getopt(argc, argv, "d:e:p:l:o:ch")) != -1) {
		switch (ch) {
		case 'd': o->dev = optarg; break;
		case 'e': o->eid = (uint32_t)strtoul(optarg, NULL, 0); break;
		case 'p': o->pa = strtoull(optarg, NULL, 0); break;
		case 'l': o->len = strtoull(optarg, NULL, 0); break;
		case 'c': o->ctrl = 1; break;
		case 'o':
			for (o->op = 0; o->op <= OP_READ; o->op++)
				if (!strcmp(optarg, op_name[o->op]))
					break;
			if (o->op > OP_READ)
				return -1;
			break;
		default:
			return -1;
		}
	}
	if (!o->len || o->len % 8 || o->len > PG)
		return -1;
	if (o->ctrl == !!o->pa)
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

	if (o.ctrl) {
		c.ctrl_page = aligned_alloc(PG, PG);
		if (!c.ctrl_page || mlock(c.ctrl_page, PG) != 0) {
			fprintf(stderr, "ctrl page alloc/mlock failed\n");
			return 1;
		}
		for (uint64_t w = 0; w < PG / 8; w++)
			c.ctrl_page[w] = CTRL_TAG | w;
		o.pa = pagemap_pa(c.ctrl_page);
		if (!o.pa) {
			fprintf(stderr, "pagemap gave no PA (run as root)\n");
			return 1;
		}
		printf("[ctrl] own DRAM page va=%p pa=0x%" PRIx64 "\n", (void *)c.ctrl_page, o.pa);
	} else if (iomem_report(o.pa, o.len) != 0) {
		fprintf(stderr, "0x%" PRIx64 " is System RAM (or /proc/iomem unreadable), refusing\n", o.pa);
		return 1;
	}

	printf("=== udma_bar_probe op=%s dev=%s eid=%u pa=0x%" PRIx64 " len=0x%" PRIx64 "%s ===\n",
	       op_name[o.op], o.dev, o.eid, o.pa, o.len, o.ctrl ? " (control)" : "");

	if (setup(&c, &o) != 0)
		goto out;
	if (o.op == OP_NONE) {
		printf("[done] registered only, the target was not touched\n");
		ret = 0;
		goto out;
	}
	if (run(&c, &o) == 0)
		ret = 0;
out:
	teardown(&c);
	if (c.ctrl_page) {
		munlock(c.ctrl_page, PG);
		free(c.ctrl_page);
	}
	return ret;
}
