// SPDX-License-Identifier: GPL-2.0
/*
 * hbm_peek：CPU 直接读 GPU HBM 的最小内核模块。
 *
 *   HBM_PEEK_SET  : ioremap(pa, size)，内存属性为 Device-nGnRE（arm64 默认 ioremap）
 *   HBM_PEEK_READ : 内核 readq 窗口内某个 8 字节
 *   mmap          : 把同一段 pa 以 Device-nGnRE 映射到用户态（热路径用这个，无系统调用）
 *
 * Device 属性不允许预取/推测读和访问合并，用户态“先读 flag 再读 HBM”
 * 的程序顺序就是总线上读请求真实发出的顺序。不要换成 ioremap_wc。
 *
 * 只校验对齐、且必须落在某个 PCI BAR 内；仅限 root 调试使用。
 */
#include <linux/fs.h>
#include <linux/io.h>
#include <linux/miscdevice.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/pci.h>
#include <linux/uaccess.h>
#include <linux/version.h>

#include "hbm_peek.h"

static DEFINE_MUTEX(g_lock);
static void __iomem *g_va;
static u64 g_pa;
static u64 g_size;
static atomic_t g_maps = ATOMIC_INIT(0);

static void hbm_peek_unmap_locked(void)
{
	if (g_va) {
		iounmap(g_va);
		pr_info("hbm_peek: iounmap pa=0x%llx size=0x%llx\n", g_pa, g_size);
	}
	g_va = NULL;
	g_pa = 0;
	g_size = 0;
}

/*
 * 填错 PA 时读到没有路由的地址会让整机挂死，所以只接受完整落在
 * 某个 PCI 设备 memory BAR 内的范围。
 */
static bool in_pci_bar(u64 pa, u64 size)
{
	struct pci_dev *pdev = NULL;
	int i;

	for_each_pci_dev(pdev) {
		for (i = 0; i < PCI_STD_NUM_BARS; i++) {
			struct resource *r = &pdev->resource[i];

			if (!(r->flags & IORESOURCE_MEM) || !r->start)
				continue;
			if (pa >= r->start && pa + size - 1 <= r->end) {
				pr_info("hbm_peek: pa=0x%llx in %s BAR%d [0x%llx-0x%llx]\n",
					pa, pci_name(pdev), i, (u64)r->start, (u64)r->end);
				pci_dev_put(pdev);
				return true;
			}
		}
	}
	return false;
}

static long hbm_peek_set(struct hbm_peek_win __user *uarg)
{
	struct hbm_peek_win w;
	void __iomem *va;

	if (copy_from_user(&w, uarg, sizeof(w)))
		return -EFAULT;
	if (!w.size || !PAGE_ALIGNED(w.pa) || !PAGE_ALIGNED(w.size))
		return -EINVAL;
	if (atomic_read(&g_maps))
		return -EBUSY;

	if (!in_pci_bar(w.pa, w.size)) {
		pr_err("hbm_peek: pa=0x%llx size=0x%llx not inside any PCI memory BAR\n",
		       w.pa, w.size);
		return -EINVAL;
	}

	va = ioremap(w.pa, w.size);
	if (!va) {
		pr_err("hbm_peek: ioremap pa=0x%llx size=0x%llx failed\n", w.pa, w.size);
		return -ENOMEM;
	}
	hbm_peek_unmap_locked();
	g_va = va;
	g_pa = w.pa;
	g_size = w.size;
	pr_info("hbm_peek: ioremap pa=0x%llx size=0x%llx -> %p\n", g_pa, g_size, g_va);
	return 0;
}

static long hbm_peek_read(struct hbm_peek_rd __user *uarg)
{
	struct hbm_peek_rd r;

	if (copy_from_user(&r, uarg, sizeof(r)))
		return -EFAULT;
	if (!g_va)
		return -ENXIO;
	if ((r.off & 7) || r.off + 8 > g_size)
		return -EINVAL;
	r.val = readq(g_va + r.off);
	if (copy_to_user(uarg, &r, sizeof(r)))
		return -EFAULT;
	return 0;
}

static long hbm_peek_ioctl(struct file *f, unsigned int cmd, unsigned long arg)
{
	long ret;

	if (!capable(CAP_SYS_RAWIO))
		return -EPERM;

	mutex_lock(&g_lock);
	switch (cmd) {
	case HBM_PEEK_SET:
		ret = hbm_peek_set((struct hbm_peek_win __user *)arg);
		break;
	case HBM_PEEK_READ:
		ret = hbm_peek_read((struct hbm_peek_rd __user *)arg);
		break;
	default:
		ret = -ENOTTY;
	}
	mutex_unlock(&g_lock);
	return ret;
}

static void hbm_peek_vm_open(struct vm_area_struct *vma)
{
	atomic_inc(&g_maps);
}

static void hbm_peek_vm_close(struct vm_area_struct *vma)
{
	atomic_dec(&g_maps);
}

static const struct vm_operations_struct hbm_peek_vm_ops = {
	.open = hbm_peek_vm_open,
	.close = hbm_peek_vm_close,
};

static int hbm_peek_mmap(struct file *f, struct vm_area_struct *vma)
{
	unsigned long len = vma->vm_end - vma->vm_start;
	int ret;

	if (!capable(CAP_SYS_RAWIO))
		return -EPERM;

	mutex_lock(&g_lock);
	if (!g_va) {
		ret = -ENXIO;
		goto out;
	}
	if (vma->vm_pgoff || len > g_size) {
		ret = -EINVAL;
		goto out;
	}

#ifdef pgprot_device
	vma->vm_page_prot = pgprot_device(vma->vm_page_prot);
#else
	vma->vm_page_prot = pgprot_noncached(vma->vm_page_prot);
#endif
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 3, 0)
	vm_flags_set(vma, VM_IO | VM_PFNMAP | VM_DONTEXPAND | VM_DONTDUMP);
#else
	vma->vm_flags |= VM_IO | VM_PFNMAP | VM_DONTEXPAND | VM_DONTDUMP;
#endif
	ret = remap_pfn_range(vma, vma->vm_start, g_pa >> PAGE_SHIFT, len, vma->vm_page_prot);
	if (!ret) {
		vma->vm_ops = &hbm_peek_vm_ops;
		atomic_inc(&g_maps);
		pr_info("hbm_peek: mmap pa=0x%llx len=0x%lx -> uva=0x%lx\n",
			g_pa, len, vma->vm_start);
	}
out:
	mutex_unlock(&g_lock);
	return ret;
}

static const struct file_operations hbm_peek_fops = {
	.owner = THIS_MODULE,
	.unlocked_ioctl = hbm_peek_ioctl,
	.mmap = hbm_peek_mmap,
};

static struct miscdevice hbm_peek_misc = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "hbm_peek",
	.fops = &hbm_peek_fops,
	.mode = 0600,
};

static int __init hbm_peek_init(void)
{
	return misc_register(&hbm_peek_misc);
}

static void __exit hbm_peek_exit(void)
{
	misc_deregister(&hbm_peek_misc);
	mutex_lock(&g_lock);
	hbm_peek_unmap_locked();
	mutex_unlock(&g_lock);
}

module_init(hbm_peek_init);
module_exit(hbm_peek_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("ioremap/mmap a physical range (GPU HBM via BAR) for CPU-side ordering checks");
