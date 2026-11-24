// SPDX-License-Identifier: GPL-2.0+
/*
 * udma_pa_bridge：给 udma.ko 的 GPU P2P 接口挂一个“指定物理地址”提供者，
 * 让 URMA 把一段任意 PA（PCIe BAR、DRAM 页）注册成目的 seg，再用 UDMA
 * 环回去读写它。
 *
 * register_seg(is_gpu_seg=1) → udma_gpu_pin_seg_pages() → 本模块 pin()
 * 返回 [target_pa, target_pa + len) 的物理 SG → UMMU MATT 把 seg VA 映射
 * 到这段 PA。之后 UDMA 读写这个 seg，访问的就是 target_pa。
 *
 * 占用 udma.ko 的 NVIDIA 槽位（MetaX 槽位留给 udma_metax_p2p_bridge），
 * 注册 seg 时要把 /sys/module/udma/parameters/gpu_vendor 切到 nvidia，
 * udma_bar_probe 会自己切过去再切回来。
 *
 * 下面的结构体必须和 urma_driver sp4_driver 分支
 * urma/hw/udma/udma_gpu_p2p_ops.h 保持一致。
 */
#define pr_fmt(fmt) "udma_pa_bridge: " fmt

#include <linux/module.h>
#include <linux/init.h>
#include <linux/mm.h>
#include <linux/scatterlist.h>
#include <linux/sizes.h>

enum udma_gpu_vendor {
	UDMA_GPU_VENDOR_METAX = 0,
	UDMA_GPU_VENDOR_NVIDIA,
	UDMA_GPU_VENDOR_MAX
};

struct udma_gpu_p2p_pin {
	void *handle;
	struct sg_table sgt;
	uint64_t gpu_va;
	uint64_t mapped_size;
	uint32_t page_size;
	uint64_t bus_offset;
};

struct udma_gpu_p2p_ops {
	enum udma_gpu_vendor vendor;
	const char *name;
	struct module *owner;
	bool recycles_handle;
	int (*pin)(uint64_t va, uint64_t len,
		   int (*invalidate)(void *arg), void *arg,
		   struct udma_gpu_p2p_pin *out);
	void (*unpin)(void *handle, uint64_t gpu_va, bool recycled);
};

int udma_register_gpu_p2p_ops(const struct udma_gpu_p2p_ops *ops);
void udma_unregister_gpu_p2p_ops(const struct udma_gpu_p2p_ops *ops);

#define PA_BRIDGE_MAX_LEN SZ_2M

/* 0 表示没有布防：pin() 一律拒绝。udma_bar_probe 注册前写入、注册后清零。 */
static unsigned long long target_pa;
module_param(target_pa, ullong, 0644);
MODULE_PARM_DESC(target_pa, "PA the next GPU-flagged seg maps to, page aligned (0 = refuse)");

static unsigned long target_len;
module_param(target_len, ulong, 0644);
MODULE_PARM_DESC(target_len, "Bytes of target_pa a seg may cover (max 2M)");

static int pa_bridge_pin(uint64_t va, uint64_t len,
			 int (*invalidate)(void *arg), void *arg,
			 struct udma_gpu_p2p_pin *out)
{
	uint64_t pa = READ_ONCE(target_pa);
	uint64_t span = READ_ONCE(target_len);
	uint64_t start = ALIGN_DOWN(va, PAGE_SIZE);
	uint64_t size = ALIGN(va + len, PAGE_SIZE) - start;
	struct scatterlist *sg;
	unsigned int i, n;
	int ret;

	if (!pa || (pa & ~PAGE_MASK) || !len || size > span ||
	    size > PA_BRIDGE_MAX_LEN) {
		pr_err("refuse va=0x%llx len=0x%llx: target_pa=0x%llx target_len=0x%llx\n",
		       va, len, pa, span);
		return -EINVAL;
	}

	n = size >> PAGE_SHIFT;
	ret = sg_alloc_table(&out->sgt, n, GFP_KERNEL);
	if (ret)
		return ret;
	for_each_sg(out->sgt.sgl, sg, n, i) {
		sg_set_page(sg, NULL, PAGE_SIZE, 0);
		sg_dma_address(sg) = pa + ((uint64_t)i << PAGE_SHIFT);
		sg_dma_len(sg) = PAGE_SIZE;
	}

	out->handle = NULL;
	out->gpu_va = start;
	out->mapped_size = size;
	out->page_size = PAGE_SIZE;
	out->bus_offset = 0;

	pr_info("pin OK va=0x%llx len=0x%llx -> pa=0x%llx\n", start, size, pa);
	return 0;
}

static void pa_bridge_unpin(void *handle, uint64_t gpu_va, bool recycled)
{
}

static const struct udma_gpu_p2p_ops pa_bridge_ops = {
	.vendor = UDMA_GPU_VENDOR_NVIDIA,
	.name = "pa",
	.owner = THIS_MODULE,
	.recycles_handle = false,
	.pin = pa_bridge_pin,
	.unpin = pa_bridge_unpin,
};

static int __init pa_bridge_init(void)
{
	int ret = udma_register_gpu_p2p_ops(&pa_bridge_ops);

	if (ret) {
		pr_err("udma_register_gpu_p2p_ops ret=%d (udma.ko loaded? nvidia bridge already loaded?)\n",
		       ret);
		return ret;
	}
	pr_info("loaded in the nvidia slot\n");
	return 0;
}

static void __exit pa_bridge_exit(void)
{
	udma_unregister_gpu_p2p_ops(&pa_bridge_ops);
}

module_init(pa_bridge_init);
module_exit(pa_bridge_exit);

MODULE_SOFTDEP("pre: udma");
MODULE_DESCRIPTION("UDMA GPU-P2P provider that maps a seg to a given physical address (test only)");
MODULE_LICENSE("GPL");
