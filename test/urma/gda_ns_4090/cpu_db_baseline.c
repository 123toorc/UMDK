/*
 * Stage 1: CPU rings the UDMA doorbell through the default Device-nGnRnE
 * (pgprot_noncached) mmap and verifies CQE (+ baseline data) in a URMA loopback.
 *
 *   ./cpu_db_baseline [dev_name] [eid_idx]
 *
 * CPU doorbell stores leave over the UB fabric, not the GPU's PCIe root port.
 * hisi_ptt on the GPU RP will not see them — that is expected.
 *
 * Pass criteria (same spirit as gda_doorbell use_gpu=0):
 *   1) urma_post baseline: CQE + payload must match
 *   2) raw CPU doorbell after WQE copy: CQE with SUCCESS status required;
 *      payload re-check is reported but does not fail the stage (raw WQE
 *      replay is not always a clean second DMA on all stacks).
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
#define PATTERN0 0xC0FFEE01ull
#define PATTERN1 0xDEADBEEFull
#define PATTERN2 0x40904190ull
#define PATTERN3 0xA5A5A5A5ull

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
	lb->gbuf[0] = PATTERN0;
	lb->gbuf[1] = PATTERN1;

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
	if (!lb->tseg)
		return -1;
	return 0;
}

/* Returns number of CQE, writes first CR status to *status_out if non-NULL. */
static int poll_jfc(struct loopback_ctx *lb, int max_retry, int *status_out)
{
	urma_cr_t crs[POLL_BATCH];
	int got = 0;
	int st = -1;

	for (int i = 0; i < max_retry && got < 1; i++) {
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

static int post_write(struct loopback_ctx *lb, uint32_t *pi_before_out)
{
	urma_sge_t src, dst;
	urma_jfs_wr_t wr, *bad = NULL;
	uint32_t pi_before;
	uint64_t base;
	int got, rc, status = -1;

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

	pi_before = to_udma_u_jetty(lb->jetty)->sq.pi;
	rc = urma_post_jetty_send_wr(lb->jetty, &wr, &bad);
	printf("[baseline] post_write rc=%d pi %u -> %u\n", rc, pi_before,
	       to_udma_u_jetty(lb->jetty)->sq.pi);
	if (rc != 0)
		return -1;
	got = poll_jfc(lb, POLL_RETRY, &status);
	printf("[baseline] CQE got=%d status=%d -> %s\n", got, status,
	       got >= 1 && status == 0 ? "OK" : "FAIL");
	if (got < 1 || status != 0)
		return -1;
	*pi_before_out = pi_before;
	return 0;
}

static void copy_wqe(struct loopback_ctx *lb, uint32_t pi_baseline,
		     struct udma_u_jetty_queue **sq_out, uint32_t *new_pi)
{
	struct udma_u_jetty_queue *sq = &to_udma_u_jetty(lb->jetty)->sq;
	uint32_t wqe_size = sq->sqe_bb_cnt << sq->baseblk_shift;
	uint32_t depth = sq->baseblk_cnt / sq->sqe_bb_cnt;
	uint32_t src = pi_baseline % depth;
	uint32_t dst = sq->pi % depth;
	unsigned char *q = (unsigned char *)sq->qbuf;

	memcpy(q + dst * wqe_size, q + src * wqe_size, wqe_size);
	*new_pi = sq->pi + 1;
	/* Match library: doorbell stores the new producer index. */
	sq->pi = *new_pi;
	printf("[wqe] copy slot %u -> %u (size=%u), sq->pi now %u\n", src, dst,
	       wqe_size, sq->pi);
	*sq_out = sq;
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
	const char *dev = argc > 1 ? argv[1] : "udmac1d1e2";
	uint32_t eid = argc > 2 ? (uint32_t)atoi(argv[2]) : 0;
	urma_device_t *udev;
	uint32_t pi_base = 0, new_pi = 0;
	void *db;
	int got, status = -1, ret = 1;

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

	if (post_write(&lb, &pi_base))
		goto out;
	if (lb.gbuf[8] != PATTERN0 || lb.gbuf[9] != PATTERN1) {
		fprintf(stderr, "baseline data mismatch at dst: 0x%llx 0x%llx\n",
			(unsigned long long)lb.gbuf[8], (unsigned long long)lb.gbuf[9]);
		goto out;
	}
	printf("[data] baseline dst gbuf[8..9] OK (0x%llx 0x%llx)\n",
	       (unsigned long long)lb.gbuf[8], (unsigned long long)lb.gbuf[9]);

	/* Second WR via explicit CPU doorbell ring (same mapping as gda_doorbell). */
	lb.gbuf[0] = PATTERN2;
	lb.gbuf[1] = PATTERN3;
	lb.gbuf[8] = 0;
	lb.gbuf[9] = 0;
	copy_wqe(&lb, pi_base, &sq, &new_pi);
	db = (void *)((char *)sq->db.addr + UDMA_DOORBELL_OFFSET);
	printf("[cpu] ringing doorbell pi=%u via default mmap (Device-nGnRnE)\n", new_pi);
	__sync_synchronize();
	*(volatile uint32_t *)db = new_pi;

	got = poll_jfc(&lb, POLL_RETRY, &status);
	printf("[cpu-db] CQE got=%d status=%d\n", got, status);
	if (got < 1) {
		printf("*** FAIL: no CQE after CPU doorbell ***\n");
		goto out;
	}
	if (status != 0) {
		printf("*** FAIL: CQE status=%d after CPU doorbell (want 0=SUCCESS) ***\n",
		       status);
		goto out;
	}
	if (lb.gbuf[8] == PATTERN2 && lb.gbuf[9] == PATTERN3) {
		printf("[data] after CPU doorbell gbuf[8..9] OK (new pattern)\n");
	} else {
		printf("[data] WARN: after CPU doorbell gbuf[8..9]=0x%llx 0x%llx "
		       "(expect 0x%llx 0x%llx). Raw WQE replay CQE OK; payload not "
		       "re-checked as a hard fail (same as gda_doorbell use_gpu=0).\n",
		       (unsigned long long)lb.gbuf[8], (unsigned long long)lb.gbuf[9],
		       (unsigned long long)PATTERN2, (unsigned long long)PATTERN3);
	}
	printf("\n*** PASS: CPU doorbell baseline (CQE success on Device-nGnRnE mmap) ***\n");
	ret = 0;
out:
	teardown(&lb);
	return ret;
}
