/*
 * URMA setup for stage-3 GPU doorbell probe. Built with gcc so nvcc never
 * sees udma_u_common.h → arm_neon.h (nvcc + GCC 12 neon builtins break).
 */
#define _GNU_SOURCE
#include "gpu_db_urma.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "udma_u_common.h"
#include "urma_api.h"

#ifndef UDMA_DOORBELL_OFFSET
#define UDMA_DOORBELL_OFFSET 0x80
#endif

struct gpu_db_urma {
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

struct gpu_db_urma *gpu_db_urma_open(const char *dev, uint32_t eid)
{
	struct gpu_db_urma *u;
	urma_device_t *udev;
	urma_jfc_cfg_t jfc_cfg;
	urma_jfr_cfg_t jfr_cfg;
	urma_jetty_cfg_t jcfg;
	urma_seg_cfg_t scfg;
	urma_token_t token;
	urma_rjetty_t rjetty;
	urma_import_seg_flag_t iflag;

	u = calloc(1, sizeof(*u));
	if (!u)
		return NULL;
	if (urma_init(NULL) != URMA_SUCCESS)
		goto fail;
	udev = urma_get_device_by_name((char *)dev);
	if (!udev)
		goto fail;
	u->ctx = urma_create_context(udev, eid);
	if (!u->ctx)
		goto fail;
	u->jfce = urma_create_jfce(u->ctx);
	memset(&jfc_cfg, 0, sizeof(jfc_cfg));
	jfc_cfg.depth = 512;
	jfc_cfg.jfce = u->jfce;
	u->jfc = urma_create_jfc(u->ctx, &jfc_cfg);
	memset(&jfr_cfg, 0, sizeof(jfr_cfg));
	jfr_cfg.depth = 16;
	jfr_cfg.trans_mode = URMA_TM_RC;
	jfr_cfg.max_sge = 1;
	jfr_cfg.jfc = u->jfc;
	u->jfr = urma_create_jfr(u->ctx, &jfr_cfg);
	memset(&jcfg, 0, sizeof(jcfg));
	jcfg.flag.bs.share_jfr = 1;
	jcfg.jfs_cfg.depth = 64;
	jcfg.jfs_cfg.trans_mode = URMA_TM_RC;
	jcfg.jfs_cfg.max_sge = 1;
	jcfg.jfs_cfg.max_rsge = 1;
	jcfg.jfs_cfg.rnr_retry = URMA_TYPICAL_RNR_RETRY;
	jcfg.jfs_cfg.err_timeout = URMA_TYPICAL_ERR_TIMEOUT;
	jcfg.jfs_cfg.jfc = u->jfc;
	jcfg.shared.jfr = u->jfr;
	jcfg.shared.jfc = u->jfc;
	u->jetty = urma_create_jetty(u->ctx, &jcfg);
	if (!u->jfce || !u->jfc || !u->jfr || !u->jetty)
		goto fail;

	u->gbuf = aligned_alloc(4096, 4096);
	if (!u->gbuf)
		goto fail;
	memset(u->gbuf, 0, 4096);
	memset(&scfg, 0, sizeof(scfg));
	scfg.va = (uint64_t)(uintptr_t)u->gbuf;
	scfg.len = 4096;
	scfg.flag.bs.access = URMA_ACCESS_READ | URMA_ACCESS_WRITE;
	u->lseg = urma_register_seg(u->ctx, &scfg);
	memset(&token, 0, sizeof(token));
	memset(&rjetty, 0, sizeof(rjetty));
	rjetty.jetty_id = u->jetty->jetty_id;
	rjetty.trans_mode = u->jetty->jetty_cfg.jfs_cfg.trans_mode;
	rjetty.type = URMA_JETTY;
	u->tjetty = urma_import_jetty(u->ctx, &rjetty, &token);
	if (!u->tjetty || urma_bind_jetty(u->jetty, u->tjetty) != URMA_SUCCESS)
		goto fail;
	memset(&iflag, 0, sizeof(iflag));
	iflag.bs.mapping = URMA_SEG_MAPPED;
	iflag.bs.access = URMA_ACCESS_READ | URMA_ACCESS_WRITE;
	u->tseg = urma_import_seg(u->ctx, &u->lseg->seg, &token, 0, iflag);
	if (!u->lseg || !u->tseg)
		goto fail;
	printf("[urma] jetty id=%u db.addr=%p\n", u->jetty->jetty_id.id,
	       to_udma_u_jetty(u->jetty)->sq.db.addr);
	fflush(stdout);
	return u;
fail:
	gpu_db_urma_close(u);
	return NULL;
}

int gpu_db_urma_doorbell(struct gpu_db_urma *u, size_t page_size,
			 void **page_out, uintptr_t *reg_off_out)
{
	struct udma_u_jetty_queue *sq;
	uintptr_t addr;

	if (!u || !u->jetty || !page_out || !reg_off_out)
		return -1;
	sq = &to_udma_u_jetty(u->jetty)->sq;
	addr = (uintptr_t)sq->db.addr;
	*page_out = (void *)(addr & ~(uintptr_t)(page_size - 1));
	*reg_off_out = (addr + UDMA_DOORBELL_OFFSET) & (page_size - 1);
	return 0;
}

void gpu_db_urma_close(struct gpu_db_urma *u)
{
	if (!u)
		return;
	if (u->tseg)
		(void)urma_unimport_seg(u->tseg);
	if (u->tjetty)
		(void)urma_unimport_jetty(u->tjetty);
	if (u->ctx)
		(void)urma_delete_context(u->ctx);
	(void)urma_uninit();
	free(u->gbuf);
	free(u);
}
