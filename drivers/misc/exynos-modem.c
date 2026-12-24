// SPDX-License-Identifier: GPL-2.0-only
/*
 * Access to the modem of the Samsung Exynos 7870 for a user space loader
 *
 * The modem runs from reserved DRAM. The secure firmware checks the image
 * there and owns the power control; what is left for the kernel is to map the
 * memory, pass the few allowed secure calls on, and handle the mailbox. The
 * GNSS core needs the modem running too: they share the radio chip.
 */
#include <linux/arm-smccc.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/miscdevice.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_reserved_mem.h>
#include <linux/platform_device.h>
#include <linux/poll.h>
#include <linux/uaccess.h>

#define SMC_CP		0x82000700
#define SMC_SSS_CLK	0x82001011

#define MBOX_INTCR0	0x0c
#define MBOX_INTSR0	0x14
#define MBOX_INTGR1	0x1c
#define MBOX_INTCR1	0x20
#define MBOX_ISSR(n)	(0x80 + 4 * (n))

struct cp_smc { u32 id, a1, a2, a3; s32 ret; };
struct cp_mbox { u32 reg, val; };
#define CP_IOC_SMC	_IOWR('P', 1, struct cp_smc)
#define CP_IOC_MBOX_GET	_IOWR('P', 2, struct cp_mbox)
#define CP_IOC_MBOX_SET	_IOW('P', 3, struct cp_mbox)
#define CP_IOC_RING	_IOW('P', 4, u32)

#define EV_ACTIVE	BIT(30)
#define EV_WDT		BIT(31)

static void __iomem *mbox;
static struct reserved_mem *cp_mem, *cp_sysram;
static atomic_t events = ATOMIC_INIT(0);
static DECLARE_WAIT_QUEUE_HEAD(wq);

static irqreturn_t cp_mbox_irq(int irq, void *d)
{
	u32 s = readl(mbox + MBOX_INTSR0) & GENMASK(31, 16);

	if (!s)
		return IRQ_NONE;
	writel(s, mbox + MBOX_INTCR0);
	atomic_or(s >> 16, &events);
	wake_up(&wq);
	return IRQ_HANDLED;
}

/* only the secure firmware can clear these two: report once and mask */
static irqreturn_t cp_fail_irq(int irq, void *d)
{
	disable_irq_nosync(irq);
	atomic_or((u32)(uintptr_t)d, &events);
	wake_up(&wq);
	return IRQ_HANDLED;
}

static long cp_ioctl(struct file *f, unsigned int cmd, unsigned long arg)
{
	void __user *u = (void __user *)arg;
	struct arm_smccc_res r;
	struct cp_smc s;
	struct cp_mbox m;
	u32 v;

	switch (cmd) {
	case CP_IOC_SMC:
		if (copy_from_user(&s, u, sizeof(s)))
			return -EFAULT;
		if (s.id != SMC_CP && s.id != SMC_SSS_CLK)
			return -EPERM;
		arm_smccc_smc(s.id, s.a1, s.a2, s.a3, 0, 0, 0, 0, &r);
		s.ret = r.a0;
		return copy_to_user(u, &s, sizeof(s)) ? -EFAULT : 0;
	case CP_IOC_MBOX_GET:
		if (copy_from_user(&m, u, sizeof(m)) || m.reg > 63)
			return -EFAULT;
		m.val = readl(mbox + MBOX_ISSR(m.reg));
		return copy_to_user(u, &m, sizeof(m)) ? -EFAULT : 0;
	case CP_IOC_MBOX_SET:
		if (copy_from_user(&m, u, sizeof(m)) || m.reg > 63)
			return -EFAULT;
		writel(m.val, mbox + MBOX_ISSR(m.reg));
		return 0;
	case CP_IOC_RING:
		if (get_user(v, (u32 __user *)u) || v > 15)
			return -EFAULT;
		wmb();	/* the shared memory before the interrupt */
		writel(BIT(v), mbox + MBOX_INTGR1);
		return 0;
	}
	return -ENOTTY;
}

static ssize_t cp_read(struct file *f, char __user *buf, size_t n, loff_t *p)
{
	u32 e;

	if (n < sizeof(e))
		return -EINVAL;
	if (wait_event_interruptible(wq, atomic_read(&events)))
		return -ERESTARTSYS;
	e = atomic_xchg(&events, 0);
	return copy_to_user(buf, &e, sizeof(e)) ? -EFAULT : sizeof(e);
}

static __poll_t cp_poll(struct file *f, poll_table *w)
{
	poll_wait(f, &wq, w);
	return atomic_read(&events) ? EPOLLIN | EPOLLRDNORM : 0;
}

/* The memory of the modem, followed by the DRAM training data, read only */
static int cp_mmap(struct file *f, struct vm_area_struct *vma)
{
	unsigned long off = vma->vm_pgoff << PAGE_SHIFT, len = vma->vm_end - vma->vm_start, pa;

	if (off == cp_mem->size && len == PAGE_SIZE && !(vma->vm_flags & VM_WRITE)) {
		vm_flags_clear(vma, VM_MAYWRITE);
		pa = cp_sysram->base;
	} else if (off < cp_mem->size && len <= cp_mem->size - off) {
		pa = cp_mem->base + off;
	} else {
		return -EINVAL;
	}
	vma->vm_page_prot = pgprot_writecombine(vma->vm_page_prot);
	return remap_pfn_range(vma, vma->vm_start, PHYS_PFN(pa), len, vma->vm_page_prot);
}

static const struct file_operations cp_fops = {
	.owner = THIS_MODULE,
	.unlocked_ioctl = cp_ioctl,
	.read = cp_read,
	.poll = cp_poll,
	.mmap = cp_mmap,
};

static struct miscdevice cp_misc = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "exynos-modem",
	.fops = &cp_fops,
	.mode = 0600,
};

static struct reserved_mem *cp_region(struct device *dev, int i)
{
	struct device_node *np = of_parse_phandle(dev->of_node, "memory-region", i);
	struct reserved_mem *mem = np ? of_reserved_mem_lookup(np) : NULL;

	of_node_put(np);
	return mem;
}

static int cp_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	int irq, ret;

	cp_mem = cp_region(dev, 0);
	cp_sysram = cp_region(dev, 1);
	if (!cp_mem || !cp_sysram)
		return dev_err_probe(dev, -EINVAL, "no reserved memory\n");

	mbox = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(mbox))
		return PTR_ERR(mbox);
	writel(0xffff, mbox + MBOX_INTCR1);

	irq = platform_get_irq_byname(pdev, "mailbox");
	if (irq < 0)
		return irq;
	ret = devm_request_irq(dev, irq, cp_mbox_irq, 0, "modem mailbox", &events);
	if (ret)
		return ret;

	irq = platform_get_irq_byname(pdev, "active");
	if (irq < 0)
		return irq;
	ret = devm_request_irq(dev, irq, cp_fail_irq, 0, "modem active",
			       (void *)(uintptr_t)EV_ACTIVE);
	if (ret)
		return ret;

	irq = platform_get_irq_byname(pdev, "watchdog");
	if (irq < 0)
		return irq;
	ret = devm_request_irq(dev, irq, cp_fail_irq, 0, "modem watchdog",
			       (void *)(uintptr_t)EV_WDT);
	if (ret)
		return ret;

	cp_misc.parent = dev;
	return misc_register(&cp_misc);
}

static void cp_remove(struct platform_device *pdev)
{
	misc_deregister(&cp_misc);
}

static const struct of_device_id cp_match[] = {
	{ .compatible = "samsung,exynos7870-modem" },
	{ }
};
MODULE_DEVICE_TABLE(of, cp_match);

static struct platform_driver cp_driver = {
	.driver = {
		.name = "exynos-modem",
		.of_match_table = cp_match,
		/* the modem would keep running with nobody to serve it */
		.suppress_bind_attrs = true,
	},
	.probe = cp_probe,
	.remove = cp_remove,
};
module_platform_driver(cp_driver);

MODULE_DESCRIPTION("Samsung Exynos 7870 modem access");
MODULE_LICENSE("GPL");
