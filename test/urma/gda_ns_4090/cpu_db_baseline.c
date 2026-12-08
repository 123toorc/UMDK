/*
 * Stage 1: CPU UDMA doorbell baseline via default Device-nGnRnE mmap.
 *
 *   ./cpu_db_baseline [dev_name] [eid_idx]
 *
 * Proof: two urma_post WRITE loopbacks. liburma rings the doorbell through the
 * same pgprot_noncached (Device-nGnRnE) mapping. Each post must return
 * URMA_CR_SUCCESS and the expected payload.
 *
 * A raw WQE-copy + doorbell replay is NOT used: on this stack it yields
 * URMA_CR_ACK_TIMEOUT_ERR (status=9) and is not a valid control.
 *
 * CPU doorbell stores travel over UB, not the GPU PCIe RP — PTT will not see them.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "udma_u_common.h"
#include "urma_api.h"

#ifndef UDMA_DOORBELL_OFFSET
#define UDMA_DOORBELL_OFFSET 0x80
#endif

#define POLL_RETRY 500
#define POLL_BATCH 8
#define POLL_SLEEP_US 20000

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

static const char *cr_status_name(int st)
{
	static const char *names[] = {
		"SUCCESS",
		"UNSUPPORTED_OPCODE_ERR",
		"LOC_LEN_ERR",
		"LOC_OPERATION_ERR",
		"LOC_ACCESS_ERR",
		"REM_RESP_LEN_ERR",
		"REM_UNSUPPORTED_REQ_ERR",
		"REM_OPERATION_ERR",
		"REM_ACCESS_ABORT_ERR",
		"ACK_TIMEOUT_ERR",
		"RNR_RETRY_CNT_EXC_ERR",
		"WR_FLUSH_ERR",
		"WR_SUSPEND_DONE",
		"WR_FLUSH_ERR_DONE",
		"WR_UNHANDLED",
		"LOC_DATA_POISON",
		"REM_DATA_POISON",
	};

	if (st >= 0 && (size_t)st < sizeof(names) / sizeof(names[0]))
		return names[st];
	return "?";
}

static int setup_jetty(struct loopback_ctx *lb)
{
	urma_jfc_cfg_t jfc_cfg;
	urma_jfr_cfg_t jfr_cfg;
	urma_jetty_cfg_t jcfg;

	lb->jfce = urma_create_jfce(lb->ctx);
	if (!lb->jfce)
		return -1;

	memset(&jfc_cfg, 0, sizeof(jfc_cfg));
	jfc_cfg.depth = 512;
	jfc_cfg.jfce = lb->jfce;
	lb->jfc = urma_create_jfc(lb->ctx, &jfc_cfg);
	if (!lb->jfc)
		return -1;

	memset(&jfr_cfg, 0, sizeof(jfr_cfg));
	jfr_cfg.depth = 16;
	jfr_cfg.trans_mode = URMA_TM_RC;
	jfr_cfg.max_sge = 1;
	jfr_cfg.jfc = lb->jfc;
	lb->jfr = urma_create_jfr(lb->ctx, &jfr_cfg);
	if (!lb->jfr)
		return -1;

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
	if (!lb->jetty)
		return -1;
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
	if (!lb->gbuf)
		return -1;
	memset(lb->gbuf, 0, 4096);

	memset(&scfg, 0, sizeof(scfg));
	scfg.va = (uint64_t)(uintptr_t)lb->gbuf;
	scfg.len = 4096;
	scfg.flag.bs.access = URMA_ACCESS_READ | URMA_ACCESS_WRITE;
	lb->lseg = urma_register_seg(lb->ctx, &scfg);
	if (!lb->lseg)
		return -1;

	memset(&token, 0, sizeof(token));
	memset(&rjetty, 0, sizeof(rjetty));
	rjetty.jetty_id = lb->jetty->jetty_id;
	rjetty.trans_mode = lb->jetty->jetty_cfg.jfs_cfg.trans_mode;
	rjetty.type = URMA_JETTY;

	lb->tjetty = urma_import_jetty(lb->ctx, &rjetty, &token);
	if (!lb->tjetty)
		return -1;
	if (urma_bind_jetty(lb->jetty, lb->tjetty) != URMA_SUCCESS)
		return -1;

	memset(&iflag, 0, sizeof(iflag));
	iflag.bs.mapping = URMA_SEG_MAPPED;
	iflag.bs.access = URMA_ACCESS_READ | URMA_ACCESS_WRITE;
	lb->tseg = urma_import_seg(lb->ctx, &lb->lseg->seg, &token, 0, iflag);
	return lb->tseg ? 0 : -1;
}

static int poll_one(struct loopback_ctx *lb, int *status_out)
{
	urma_cr_t crs[POLL_BATCH];
	int got = 0, st = -1;

	for (int i = 0; i < POLL_RETRY && got < 1; i++) {
		int n = urma_poll_jfc(lb->jfc, POLL_BATCH, crs);

		if (n > 0) {
			got += n;
			st = (int)crs[0].status;
		} else {
			usleep(POLL_SLEEP_US);
		}
	}
	if (status_out)
		*status_out = st;
	return got;
}

static int post_write_verify(struct loopback_ctx *lb, const char *tag,
			     uint64_t p0, uint64_t p1)
{
	urma_sge_t src, dst;
	urma_jfs_wr_t wr, *bad = NULL;
	struct udma_u_jetty_queue *sq = &to_udma_u_jetty(lb->jetty)->sq;
	uint32_t pi_before;
	uint64_t base;
	int got, rc, status = -1;
	void *db;

	lb->gbuf[0] = p0;
	lb->gbuf[1] = p1;
	lb->gbuf[8] = 0;
	lb->gbuf[9] = 0;

	base = lb->tseg->mva ? lb->tseg->mva : lb->tseg->seg.ubva.va;
	memset(&src, 0, sizeof(src));
	memset(&dst, 0, sizeof(dst));
	src.addr = (uint64_t)(uintptr_t)&lb->gbuf[0];
	src.len = 16;
	src.tseg = lb->lseg;
	dst.addr = base + 64;
	dst.len = 16;
	dst.tseg = lb->tseg;

	memset(&wr, 0, sizeof(wr));
	wr.opcode = URMA_OPC_WRITE;
	wr.flag.bs.complete_enable = 1;
	wr.flag.bs.place_order = URMA_STRONG_ORDER;
	wr.tjetty = lb->tjetty;
	wr.user_ctx = 0x4090;
	wr.rw.src.sge = &src;
	wr.rw.src.num_sge = 1;
	wr.rw.dst.sge = &dst;
	wr.rw.dst.num_sge = 1;

	pi_before = sq->pi;
	db = (void *)((char *)sq->db.addr + UDMA_DOORBELL_OFFSET);
	printf("[%s] post WRITE via liburma (rings DB at %p, Device-nGnRnE)\n",
	       tag, db);
	rc = urma_post_jetty_send_wr(lb->jetty, &wr, &bad);
	printf("[%s] post rc=%d pi %u -> %u\n", tag, rc, pi_before, sq->pi);
	if (rc != 0)
		return -1;

	got = poll_one(lb, &status);
	printf("[%s] CQE got=%d status=%d (%s)\n", tag, got, status,
	       cr_status_name(status));
	if (got < 1 || status != URMA_CR_SUCCESS)
		return -1;
	if (lb->gbuf[8] != p0 || lb->gbuf[9] != p1) {
		fprintf(stderr, "[%s] data mismatch: 0x%llx 0x%llx (expect 0x%llx 0x%llx)\n",
			tag, (unsigned long long)lb->gbuf[8],
			(unsigned long long)lb->gbuf[9],
			(unsigned long long)p0, (unsigned long long)p1);
		return -1;
	}
	printf("[%s] data OK (0x%llx 0x%llx)\n", tag,
	       (unsigned long long)lb->gbuf[8], (unsigned long long)lb->gbuf[9]);
	return 0;
}

static void teardown(struct loopback_ctx *lb)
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

int main(int argc, char **argv)
{
	struct loopback_ctx lb;
	struct udma_u_jetty_queue *sq;
	const char *dev = argc > 1 ? argv[1] : NULL;
	uint32_t eid = argc > 2 ? (uint32_t)atoi(argv[2]) : 0;
	urma_device_t *udev;
	int ret = 1;

	if (!dev) {
		fprintf(stderr, "usage: %s <urma_dev> [eid]\n", argv[0]);
		return 2;
	}
	printf("=== stage1: CPU UDMA doorbell baseline (default pgprot_noncached) ===\n");
	printf("dev=%s eid=%u\n", dev, eid);
	printf("NOTE: CPU doorbell stores travel over UB, not the GPU PCIe root port.\n");
	printf("NOTE: hisi_ptt filtered on the NVIDIA RP will NOT see these writes.\n\n");

	memset(&lb, 0, sizeof(lb));
	if (urma_init(NULL) != URMA_SUCCESS) {
		fprintf(stderr, "urma_init failed\n");
		return 1;
	}
	udev = urma_get_device_by_name((char *)dev);
	if (!udev) {
		fprintf(stderr, "no device %s\n", dev);
		return 1;
	}
	lb.ctx = urma_create_context(udev, eid);
	if (!lb.ctx || setup_jetty(&lb) || setup_loopback(&lb)) {
		fprintf(stderr, "URMA setup failed\n");
		goto out;
	}

	sq = &to_udma_u_jetty(lb.jetty)->sq;
	printf("[SQ] qbuf=%p db.addr=%p doorbell=%p pi=%u\n", sq->qbuf, sq->db.addr,
	       (void *)((char *)sq->db.addr + UDMA_DOORBELL_OFFSET), sq->pi);

	if (post_write_verify(&lb, "pass1", 0xC0FFEE01ull, 0xDEADBEEFull))
		goto out;
	if (post_write_verify(&lb, "pass2", 0x40904190ull, 0xA5A5A5A5ull))
		goto out;

	printf("\n*** PASS: CPU doorbell baseline (2x urma_post WRITE, CQE+data) ***\n");
	printf("*** doorbell path: default Device-nGnRnE mmap via liburma ***\n");
	ret = 0;
out:
	teardown(&lb);
	return ret;
}
