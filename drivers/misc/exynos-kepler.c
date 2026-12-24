// SPDX-License-Identifier: GPL-2.0-only
/*
 * GNSS coprocessor ("KEPLER") of the Samsung Exynos 7870
 *
 * The GNSS core sits next to the modem but has its own power control in the
 * PMU, its own mailbox and its own 4 MiB window of DRAM: the first 2 MiB hold
 * the firmware image being loaded, then come the RX and TX rings, 1 MiB each.
 * Ring pointers and boot commands ("BCMD") travel in the mailbox registers.
 *
 * Firmware and protocol live in Samsung's gpsd, which uses /dev/gnss_ipc: the
 * character device keeps the interface of the vendor driver (drivers/misc/
 * gnss_if in Samsung's 3.18 kernel for the Exynos 7870), the register sequence
 * of which is reproduced here.
 */
#include <linux/bitfield.h>
#include <linux/completion.h>
#include <linux/debugfs.h>
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/kfifo.h>
#include <linux/mfd/syscon.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_reserved_mem.h>
#include <linux/platform_device.h>
#include <linux/pm_wakeup.h>
#include <linux/poll.h>
#include <linux/regmap.h>
#include <linux/sizes.h>
#include <linux/skbuff.h>
#include <linux/uaccess.h>
#include <linux/vmalloc.h>

/* PMU */
#define PMU_GNSS_CTRL_NS		0x0040
#define  GNSS_PWRON			BIT(1)
#define  GNSS_RESET_SET			BIT(2)
#define  GNSS_ACTIVE_REQ_CLR		BIT(6)
#define  GNSS_RESET_REQ_CLR		BIT(8)
#define  GNSS_WAKEUP_REQ_CLR		BIT(15)
#define  GNSS_TCXO_26M_40M_SEL		BIT(17)
#define PMU_GNSS_CTRL_S			0x0044
#define  GNSS_START			BIT(3)
#define PMU_GNSS_STAT			0x0048
#define PMU_GNSS2AP_MEM_CONFIG		0x0090
#define  GNSS_MEM_SIZE			GENMASK(24, 16)	/* 4 MiB units */
#define  GNSS_MEM_BASE			GENMASK(13, 0)	/* 4 MiB units */
#define PMU_GNSS2AP_MIF0_ACCESS		0x0094
#define PMU_GNSS2AP_MIF1_ACCESS		0x0098
#define PMU_GNSS2AP_PERI_ACCESS_WIN	0x00ac
#define PMU_CENTRAL_SEQ_GNSS_CONFIG	0x02c0
#define PMU_RESET_AHEAD_GNSS_SYS_PWR	0x1174
#define PMU_TCXO_GATE_GNSS_SYS_PWR	0x11c4
#define PMU_RESET_ASB_GNSS_SYS_PWR	0x11c8
#define PMU_CLEANY_BUS_SYS_PWR		0x11e8
#define PMU_LOGIC_RESET_GNSS_SYS_PWR	0x11ec

/*
 * Mailbox. Our interrupts are the upper half of the "0" registers, those of
 * the GNSS core are raised through INTGR1.
 */
#define MBOX_MCUCTRL			0x00
#define  MBOX_SW_RESET			BIT(0)
#define MBOX_INTCR0			0x0c
#define MBOX_INTMR0			0x10
#define MBOX_INTSR0			0x14
#define MBOX_INTGR1			0x1c
#define MBOX_INTCR1			0x20
#define MBOX_ISSR(n)			(0x80 + 4 * (n))

/* interrupts to the GNSS core */
#define AP2GNSS_BCMD			0
#define AP2GNSS_REQ_FAULT_INFO		1
#define AP2GNSS_IPC_MSG			2
#define AP2GNSS_ACK_WAKE_SET		3
/* interrupts from the GNSS core */
#define GNSS2AP_BCMD			0
#define GNSS2AP_RSP_FAULT_INFO		1
#define GNSS2AP_IPC_MSG			2
#define GNSS2AP_REQ_WAKE_CLR		4
#define GNSS2AP_WAKE			15
/* mailbox registers */
#define REG_BCMD_CTRL(n)		(n)		/* 0-3 */
#define REG_TX_IPC_MSG			5
#define REG_RX_HEAD			10
#define REG_RX_TAIL			11
#define REG_TX_HEAD			12
#define REG_TX_TAIL			13
#define REG_FAULT_INFO(n)		(22 + (n))
#define FAULT_INFO_COUNT		10

#define IPC_MSG_DOORBELL		0x82
#define BCMD_BRANCH			4		/* does not answer */
#define BCMD_TIMEOUT_MS			200
#define BCMD_RET_MAGIC			0xff

#define GNSS_MEM_TOTAL			SZ_4M
#define GNSS_FW_SIZE			SZ_2M
#define GNSS_RX_OFFSET			SZ_2M
#define GNSS_TX_OFFSET			(SZ_2M + SZ_1M)
#define GNSS_RING_SIZE			SZ_1M

#define RXQ_MAX				2048
#define MAX_WRITE			SZ_32K
#define MAX_FAULT_IRQS			8

/* link header, little endian, frames padded to 4 bytes */
#define LINK_START			0xabcd
#define LINK_SINGLE			0xc000
struct link_header {
	__le16 start;
	__le16 seq;
	__le16 frag;
	__le16 len;		/* header included, padding not */
	u8 ch;
	u8 ch_seq;
	__le16 reserved;
} __packed;

/* user space interface of the vendor driver */
#define GNSS_IOCTL_RESET		_IO('K', 0x00)
#define GNSS_IOCTL_LOAD_FIRMWARE	_IO('K', 0x01)
#define GNSS_IOCTL_REQ_FAULT_INFO	_IO('K', 0x02)
#define GNSS_IOCTL_REQ_BCMD		_IO('K', 0x03)
#define GNSS_IOCTL_READ_FIRMWARE	_IO('K', 0x04)
#define GNSS_IOCTL_CHANGE_SENSOR_GPIO	_IO('K', 0x05)
#define GNSS_IOCTL_CHANGE_TCXO_MODE	_IO('K', 0x06)
#define GNSS_IOCTL_SET_SENSOR_POWER	_IO('K', 0x07)

struct kepler_bcmd_args {
	u16 flags;
	u16 cmd_id;
	u32 param1;
	u32 param2;
	u32 ret_val;
};

struct kepler_firmware_args {
	u32 size;
	u32 offset;
	u64 data;
};

enum kepler_state { KEPLER_OFFLINE, KEPLER_ONLINE, KEPLER_HOLD_RESET, KEPLER_FAULT };
static const char * const kepler_states[] = { "offline", "online", "held in reset", "fault" };

/*
 * Everything exchanged with the core, for debugging: open "capture" in debugfs
 * and read records of this header and "len" bytes. Messages come without the
 * link header, commands as struct kepler_bcmd_args.
 */
enum kepler_capture_type { CAPTURE_RX, CAPTURE_TX, CAPTURE_BCMD, CAPTURE_LOAD, CAPTURE_RESET };
#define CAPTURE_SIZE			SZ_4M
#define CAPTURE_MAGIC			0x4b50
struct kepler_capture_header {
	__le16 magic;
	u8 type;
	u8 lost;		/* records did not fit before this one */
	__le32 len;
	__le64 time;		/* boot time, ns */
} __packed;

struct kepler {
	struct device *dev;
	struct miscdevice misc;
	struct regmap *pmu;
	void __iomem *mbox;
	void *mem;
	dma_addr_t mem_dma;

	struct mutex lock;		/* ioctls and TX */
	enum kepler_state state;
	struct completion bcmd_done;
	struct completion fault_done;
	int fault_irqs;

	wait_queue_head_t wq;
	struct sk_buff_head rxq;
	u16 seq;
	u8 ch_seq;

	struct dentry *debugfs;
	struct mutex capture_lock;	/* capture, capture_on, capture_lost */
	wait_queue_head_t capture_wq;
	struct kfifo capture;
	bool capture_on;
	bool capture_lost;
};

static void kepler_capture(struct kepler *k, enum kepler_capture_type type, const void *data,
			   u32 len)
{
	struct kepler_capture_header hdr = {
		.magic = cpu_to_le16(CAPTURE_MAGIC),
		.type = type,
		.len = cpu_to_le32(len),
		.time = cpu_to_le64(ktime_get_boottime_ns()),
	};

	if (!READ_ONCE(k->capture_on))
		return;
	guard(mutex)(&k->capture_lock);
	if (!k->capture_on)
		return;
	if (kfifo_avail(&k->capture) < sizeof(hdr) + len) {
		k->capture_lost = true;
		return;
	}
	hdr.lost = k->capture_lost;
	k->capture_lost = false;
	kfifo_in(&k->capture, (u8 *)&hdr, sizeof(hdr));
	kfifo_in(&k->capture, (const u8 *)data, len);
	wake_up_interruptible(&k->capture_wq);
}

static u32 mbox_get(struct kepler *k, int n)
{
	return readl(k->mbox + MBOX_ISSR(n));
}

static void mbox_set(struct kepler *k, int n, u32 val)
{
	writel(val, k->mbox + MBOX_ISSR(n));
}

static void mbox_ring(struct kepler *k, int irq)
{
	writel(BIT(irq), k->mbox + MBOX_INTGR1);
}

static void kepler_set_state(struct kepler *k, enum kepler_state state)
{
	if (k->state != state)
		dev_info(k->dev, "%s -> %s\n", kepler_states[k->state], kepler_states[state]);
	WRITE_ONCE(k->state, state);
	if (state == KEPLER_OFFLINE || state == KEPLER_FAULT)
		wake_up(&k->wq);
}

/* ---- power ---- */

static void kepler_sys_powerdown_conf(struct kepler *k)
{
	regmap_write(k->pmu, PMU_CENTRAL_SEQ_GNSS_CONFIG, 0);
	regmap_write(k->pmu, PMU_RESET_AHEAD_GNSS_SYS_PWR, 0);
	regmap_write(k->pmu, PMU_CLEANY_BUS_SYS_PWR, 0);
	regmap_write(k->pmu, PMU_LOGIC_RESET_GNSS_SYS_PWR, 0);
	regmap_write(k->pmu, PMU_TCXO_GATE_GNSS_SYS_PWR, 0);
	regmap_write(k->pmu, PMU_RESET_ASB_GNSS_SYS_PWR, 0);
}

static void kepler_pmu_init(struct kepler *k)
{
	regmap_update_bits(k->pmu, PMU_GNSS2AP_MEM_CONFIG, GNSS_MEM_SIZE | GNSS_MEM_BASE,
			   FIELD_PREP(GNSS_MEM_SIZE, GNSS_MEM_TOTAL / SZ_4M) |
			   FIELD_PREP(GNSS_MEM_BASE, k->mem_dma / SZ_4M));
	regmap_write(k->pmu, PMU_GNSS2AP_MIF0_ACCESS, 0);
	regmap_write(k->pmu, PMU_GNSS2AP_MIF1_ACCESS, 0);
	regmap_write(k->pmu, PMU_GNSS2AP_PERI_ACCESS_WIN, 0);
}

static void kepler_start(struct kepler *k)
{
	kepler_set_state(k, KEPLER_ONLINE);
	regmap_update_bits(k->pmu, PMU_GNSS_CTRL_NS, GNSS_PWRON, GNSS_PWRON);
	regmap_update_bits(k->pmu, PMU_GNSS_CTRL_S, GNSS_START, GNSS_START);
}

static void kepler_hold_reset(struct kepler *k)
{
	if (k->state == KEPLER_OFFLINE)
		return;
	kepler_set_state(k, KEPLER_HOLD_RESET);
	kepler_sys_powerdown_conf(k);
	regmap_update_bits(k->pmu, PMU_GNSS_CTRL_NS, GNSS_RESET_SET, GNSS_RESET_SET);
	kepler_capture(k, CAPTURE_RESET, NULL, 0);
	usleep_range(80, 100);
	writel(readl(k->mbox + MBOX_MCUCTRL) | MBOX_SW_RESET, k->mbox + MBOX_MCUCTRL);
	udelay(5);
	skb_queue_purge(&k->rxq);
}

static void kepler_clear_rings(struct kepler *k)
{
	mbox_set(k, REG_RX_HEAD, 0);
	mbox_set(k, REG_RX_TAIL, 0);
	mbox_set(k, REG_TX_HEAD, 0);
	mbox_set(k, REG_TX_TAIL, 0);
}

/* ---- receive ---- */

static void ring_read(void *dst, const void *ring, u32 pos, u32 len)
{
	u32 first = min(len, GNSS_RING_SIZE - pos);

	memcpy(dst, ring + pos, first);
	memcpy(dst + first, ring, len - first);
}

static void kepler_receive(struct kepler *k)
{
	const void *ring = k->mem + GNSS_RX_OFFSET;
	u32 head = mbox_get(k, REG_RX_HEAD), tail = mbox_get(k, REG_RX_TAIL);

	if (head >= GNSS_RING_SIZE || tail >= GNSS_RING_SIZE) {
		dev_err_ratelimited(k->dev, "bad RX pointers %#x %#x\n", head, tail);
		return;
	}
	dma_rmb();
	while (head != tail) {
		u32 avail = (head - tail) & (GNSS_RING_SIZE - 1);
		struct link_header hdr;
		struct sk_buff *skb;
		u32 len, total;

		if (avail < sizeof(hdr))
			goto resync;
		ring_read(&hdr, ring, tail, sizeof(hdr));
		len = le16_to_cpu(hdr.len);
		total = ALIGN(len, 4);
		if (le16_to_cpu(hdr.start) != LINK_START || len < sizeof(hdr) || total > avail)
			goto resync;

		skb = alloc_skb(len, GFP_KERNEL);
		if (skb && skb_queue_len(&k->rxq) < RXQ_MAX) {
			ring_read(skb_put(skb, len), ring, tail, len);
			skb_pull(skb, sizeof(hdr));
			kepler_capture(k, CAPTURE_RX, skb->data, skb->len);
			skb_queue_tail(&k->rxq, skb);
		} else {
			kfree_skb(skb);
			dev_warn_ratelimited(k->dev, "message dropped\n");
		}
		tail = (tail + total) & (GNSS_RING_SIZE - 1);
	}
	mbox_set(k, REG_RX_TAIL, tail);
	wake_up(&k->wq);
	return;
resync:
	dev_err_ratelimited(k->dev, "bad frame at %#x, head %#x: dropping the ring\n", tail, head);
	mbox_set(k, REG_RX_TAIL, head);
	wake_up(&k->wq);
}

static irqreturn_t kepler_mbox_irq(int irq, void *data)
{
	struct kepler *k = data;
	u32 stat = readl(k->mbox + MBOX_INTSR0) & GENMASK(31, 16);

	if (!stat)
		return IRQ_NONE;
	writel(stat, k->mbox + MBOX_INTCR0);
	stat >>= 16;

	if (stat & BIT(GNSS2AP_BCMD))
		complete(&k->bcmd_done);
	if (stat & BIT(GNSS2AP_RSP_FAULT_INFO))
		complete(&k->fault_done);
	if (stat & (BIT(GNSS2AP_WAKE) | BIT(GNSS2AP_REQ_WAKE_CLR))) {
		if (stat & BIT(GNSS2AP_WAKE))
			mbox_ring(k, AP2GNSS_ACK_WAKE_SET);
		regmap_update_bits(k->pmu, PMU_GNSS_CTRL_NS, GNSS_WAKEUP_REQ_CLR,
				   GNSS_WAKEUP_REQ_CLR);
	}
	if (stat & BIT(GNSS2AP_IPC_MSG)) {
		pm_wakeup_event(k->dev, 500);
		return IRQ_WAKE_THREAD;
	}
	return IRQ_HANDLED;
}

static irqreturn_t kepler_mbox_thread(int irq, void *data)
{
	kepler_receive(data);
	return IRQ_HANDLED;
}

/* The core stopped: "active" when it hangs, the watchdog when it dies. */
static irqreturn_t kepler_fault(struct kepler *k, int irq, u32 clear, const char *what)
{
	dev_err(k->dev, "%s interrupt\n", what);
	regmap_update_bits(k->pmu, PMU_GNSS_CTRL_NS, clear, clear);
	kepler_set_state(k, KEPLER_FAULT);
	/* do not let a line that does not clear lock up the CPU */
	if (++k->fault_irqs == MAX_FAULT_IRQS) {
		dev_err(k->dev, "too many, disabling it\n");
		disable_irq_nosync(irq);
	}
	return IRQ_HANDLED;
}

static irqreturn_t kepler_active_irq(int irq, void *data)
{
	return kepler_fault(data, irq, GNSS_ACTIVE_REQ_CLR, "active");
}

static irqreturn_t kepler_wdt_irq(int irq, void *data)
{
	return kepler_fault(data, irq, GNSS_RESET_REQ_CLR, "watchdog");
}

/* ---- commands ---- */

static int kepler_bcmd(struct kepler *k, struct kepler_bcmd_args *a)
{
	reinit_completion(&k->bcmd_done);
	if (k->state == KEPLER_HOLD_RESET)
		kepler_clear_rings(k);

	mbox_set(k, REG_BCMD_CTRL(0), a->flags << 16 | a->cmd_id);
	mbox_set(k, REG_BCMD_CTRL(1), a->param1);
	mbox_set(k, REG_BCMD_CTRL(2), a->param2);
	mbox_set(k, REG_BCMD_CTRL(3), BCMD_RET_MAGIC);
	mbox_ring(k, AP2GNSS_BCMD);

	/* the boot ROM picks the command up when it starts */
	if (k->state == KEPLER_OFFLINE || k->state == KEPLER_HOLD_RESET)
		kepler_start(k);

	a->ret_val = 0;
	if (a->cmd_id == BCMD_BRANCH) {
		kepler_capture(k, CAPTURE_BCMD, a, sizeof(*a));
		return 0;
	}
	if (!wait_for_completion_timeout(&k->bcmd_done, msecs_to_jiffies(BCMD_TIMEOUT_MS))) {
		u32 ns = 0, s = 0, st = 0;

		regmap_read(k->pmu, PMU_GNSS_CTRL_NS, &ns);
		regmap_read(k->pmu, PMU_GNSS_CTRL_S, &s);
		regmap_read(k->pmu, PMU_GNSS_STAT, &st);
		dev_err(k->dev, "command %u(%#x, %#x) timed out: ctrl %#x/%#x stat %#x intsr0 %#x\n",
			a->cmd_id, a->param1, a->param2, ns, s, st, readl(k->mbox + MBOX_INTSR0));
		return -EIO;
	}
	a->ret_val = mbox_get(k, REG_BCMD_CTRL(3));
	kepler_capture(k, CAPTURE_BCMD, a, sizeof(*a));
	return 0;
}

static int kepler_fault_info(struct kepler *k, void __user *arg)
{
	u32 regs[FAULT_INFO_COUNT];
	int i;

	reinit_completion(&k->fault_done);
	mbox_ring(k, AP2GNSS_REQ_FAULT_INFO);
	if (!wait_for_completion_timeout(&k->fault_done, HZ))
		return -EFAULT;
	for (i = 0; i < FAULT_INFO_COUNT; i++)
		regs[i] = mbox_get(k, REG_FAULT_INFO(i));
	return copy_to_user(arg, regs, sizeof(regs)) ? -EFAULT : 0;
}

static int kepler_firmware(struct kepler *k, void __user *arg, bool load)
{
	struct kepler_firmware_args a;
	void __user *data;

	if (copy_from_user(&a, arg, sizeof(a)))
		return -EFAULT;
	if (a.size > GNSS_FW_SIZE || a.offset > GNSS_FW_SIZE - a.size)
		return -EFAULT;
	data = u64_to_user_ptr(a.data);
	if (load)
		kepler_capture(k, CAPTURE_LOAD, &a, 2 * sizeof(u32));
	if (load ? copy_from_user(k->mem + a.offset, data, a.size) :
		   copy_to_user(data, k->mem + a.offset, a.size))
		return -EFAULT;
	dma_wmb();
	return 0;
}

static long kepler_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct kepler *k = container_of(file->private_data, struct kepler, misc);
	void __user *uarg = (void __user *)arg;
	struct kepler_bcmd_args bcmd;
	u32 val;
	int ret = 0;

	guard(mutex)(&k->lock);
	switch (cmd) {
	case GNSS_IOCTL_RESET:
		kepler_hold_reset(k);
		return 0;
	case GNSS_IOCTL_LOAD_FIRMWARE:
		return kepler_firmware(k, uarg, true);
	case GNSS_IOCTL_READ_FIRMWARE:
		return kepler_firmware(k, uarg, false);
	case GNSS_IOCTL_REQ_FAULT_INFO:
		return kepler_fault_info(k, uarg);
	case GNSS_IOCTL_REQ_BCMD:
		if (copy_from_user(&bcmd, uarg, sizeof(bcmd)))
			return -EFAULT;
		ret = kepler_bcmd(k, &bcmd);
		if (!ret && copy_to_user(uarg, &bcmd, sizeof(bcmd)))
			ret = -EFAULT;
		return ret;
	case GNSS_IOCTL_CHANGE_TCXO_MODE:
		if (get_user(val, (u32 __user *)uarg))
			return -EFAULT;
		return regmap_update_bits(k->pmu, PMU_GNSS_CTRL_NS, GNSS_TCXO_26M_40M_SEL,
					  val ? GNSS_TCXO_26M_40M_SEL : 0);
	case GNSS_IOCTL_CHANGE_SENSOR_GPIO:
	case GNSS_IOCTL_SET_SENSOR_POWER:
		return 0;	/* step counter sensor behind the GNSS core: not fitted */
	}
	return -ENOTTY;
}

/* ---- file operations ---- */

static ssize_t kepler_write(struct file *file, const char __user *buf, size_t count, loff_t *ppos)
{
	struct kepler *k = container_of(file->private_data, struct kepler, misc);
	size_t total = ALIGN(sizeof(struct link_header) + count, 4);
	void *ring = k->mem + GNSS_TX_OFFSET;
	struct link_header *hdr;
	u32 head, tail, first;
	void *frame;

	if (!count || count > MAX_WRITE)
		return -EINVAL;
	frame = kzalloc(total, GFP_KERNEL);
	if (!frame)
		return -ENOMEM;
	hdr = frame;
	if (copy_from_user(hdr + 1, buf, count)) {
		kfree(frame);
		return -EFAULT;
	}

	kepler_capture(k, CAPTURE_TX, hdr + 1, count);
	mutex_lock(&k->lock);
	head = mbox_get(k, REG_TX_HEAD);
	tail = mbox_get(k, REG_TX_TAIL);
	if (head >= GNSS_RING_SIZE || tail >= GNSS_RING_SIZE ||
	    ((tail - head - 1) & (GNSS_RING_SIZE - 1)) < total) {
		mutex_unlock(&k->lock);
		kfree(frame);
		return -ENOSPC;
	}
	hdr->start = cpu_to_le16(LINK_START);
	hdr->seq = cpu_to_le16(++k->seq);
	hdr->frag = cpu_to_le16(LINK_SINGLE);
	hdr->len = cpu_to_le16(sizeof(*hdr) + count);
	hdr->ch_seq = ++k->ch_seq;
	first = min_t(u32, total, GNSS_RING_SIZE - head);
	memcpy(ring + head, frame, first);
	memcpy(ring, frame + first, total - first);
	dma_wmb();
	mbox_set(k, REG_TX_HEAD, (head + total) & (GNSS_RING_SIZE - 1));
	mbox_set(k, REG_TX_IPC_MSG, IPC_MSG_DOORBELL);
	mbox_ring(k, AP2GNSS_IPC_MSG);
	mutex_unlock(&k->lock);
	kfree(frame);
	return count;
}

static ssize_t kepler_read(struct file *file, char __user *buf, size_t count, loff_t *ppos)
{
	struct kepler *k = container_of(file->private_data, struct kepler, misc);
	struct sk_buff *skb = skb_dequeue(&k->rxq);
	size_t len;

	if (!skb)
		return 0;	/* as the vendor driver, gpsd polls first */
	len = min_t(size_t, skb->len, count);
	if (copy_to_user(buf, skb->data, len)) {
		kfree_skb(skb);
		return -EFAULT;
	}
	if (skb->len > len) {
		skb_pull(skb, len);
		skb_queue_head(&k->rxq, skb);
	} else {
		consume_skb(skb);
	}
	return len;
}

static __poll_t kepler_poll(struct file *file, poll_table *wait)
{
	struct kepler *k = container_of(file->private_data, struct kepler, misc);
	enum kepler_state state;

	poll_wait(file, &k->wq, wait);
	state = READ_ONCE(k->state);
	if (!skb_queue_empty(&k->rxq) && state != KEPLER_OFFLINE)
		return EPOLLIN | EPOLLRDNORM;
	if (state == KEPLER_OFFLINE || state == KEPLER_FAULT)
		return EPOLLHUP;
	return 0;
}

static int kepler_open(struct inode *inode, struct file *file)
{
	return 0;	/* misc_open() set private_data */
}

static int kepler_release(struct inode *inode, struct file *file)
{
	struct kepler *k = container_of(file->private_data, struct kepler, misc);

	skb_queue_purge(&k->rxq);
	return 0;
}

static const struct file_operations kepler_fops = {
	.owner = THIS_MODULE,
	.open = kepler_open,
	.release = kepler_release,
	.read = kepler_read,
	.write = kepler_write,
	.poll = kepler_poll,
	.unlocked_ioctl = kepler_ioctl,
};

/* ---- capture ---- */

static int kepler_capture_open(struct inode *inode, struct file *file)
{
	struct kepler *k = inode->i_private;
	void *buf;
	int ret;

	guard(mutex)(&k->capture_lock);
	if (k->capture_on)
		return -EBUSY;
	buf = vmalloc(CAPTURE_SIZE);
	if (!buf)
		return -ENOMEM;
	ret = kfifo_init(&k->capture, buf, CAPTURE_SIZE);
	if (ret) {
		vfree(buf);
		return ret;
	}
	file->private_data = k;
	k->capture_lost = false;
	WRITE_ONCE(k->capture_on, true);
	return stream_open(inode, file);
}

static int kepler_capture_release(struct inode *inode, struct file *file)
{
	struct kepler *k = file->private_data;

	guard(mutex)(&k->capture_lock);
	WRITE_ONCE(k->capture_on, false);
	vfree(k->capture.kfifo.data);
	return 0;
}

static ssize_t kepler_capture_read(struct file *file, char __user *buf, size_t count, loff_t *ppos)
{
	struct kepler *k = file->private_data;
	unsigned int copied = 0;
	int ret;

	if (kfifo_is_empty(&k->capture)) {
		if (file->f_flags & O_NONBLOCK)
			return -EAGAIN;
		ret = wait_event_interruptible(k->capture_wq, !kfifo_is_empty(&k->capture));
		if (ret)
			return ret;
	}
	guard(mutex)(&k->capture_lock);
	ret = kfifo_to_user(&k->capture, buf, count, &copied);
	return ret ?: copied;
}

static const struct file_operations kepler_capture_fops = {
	.owner = THIS_MODULE,
	.open = kepler_capture_open,
	.release = kepler_capture_release,
	.read = kepler_capture_read,
};

/* ---- probe ---- */

static int kepler_get_memory(struct kepler *k)
{
	struct device_node *np = of_parse_phandle(k->dev->of_node, "memory-region", 0);
	struct reserved_mem *rmem = np ? of_reserved_mem_lookup(np) : NULL;
	dma_addr_t dma;
	void *mem;

	of_node_put(np);
	if (rmem) {
		if (rmem->size < GNSS_MEM_TOTAL || !IS_ALIGNED(rmem->base, SZ_4M))
			return -EINVAL;
		k->mem_dma = rmem->base;
		k->mem = devm_memremap(k->dev, rmem->base, GNSS_MEM_TOTAL, MEMREMAP_WC);
		return PTR_ERR_OR_ZERO(k->mem);
	}
	/* no reservation: the window only has to be aligned to its size */
	mem = dmam_alloc_coherent(k->dev, 2 * GNSS_MEM_TOTAL - PAGE_SIZE, &dma, GFP_KERNEL);
	if (!mem)
		return -ENOMEM;
	k->mem_dma = ALIGN(dma, SZ_4M);
	k->mem = mem + (k->mem_dma - dma);
	return 0;
}

static int kepler_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct kepler *k;
	int ret, irq;

	k = devm_kzalloc(dev, sizeof(*k), GFP_KERNEL);
	if (!k)
		return -ENOMEM;
	k->dev = dev;
	mutex_init(&k->lock);
	init_completion(&k->bcmd_done);
	init_completion(&k->fault_done);
	init_waitqueue_head(&k->wq);
	init_waitqueue_head(&k->capture_wq);
	mutex_init(&k->capture_lock);
	skb_queue_head_init(&k->rxq);
	platform_set_drvdata(pdev, k);

	k->mbox = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(k->mbox))
		return PTR_ERR(k->mbox);
	k->pmu = dev->of_node ?
		syscon_regmap_lookup_by_phandle(dev->of_node, "samsung,pmu-syscon") :
		syscon_regmap_lookup_by_compatible("samsung,exynos7870-pmu");
	if (IS_ERR(k->pmu))
		return dev_err_probe(dev, PTR_ERR(k->pmu), "no PMU\n");
	ret = kepler_get_memory(k);
	if (ret)
		return dev_err_probe(dev, ret, "no memory\n");
	memset(k->mem, 0, GNSS_MEM_TOTAL);

	writel(0xffff, k->mbox + MBOX_INTCR1);
	kepler_pmu_init(k);
	device_init_wakeup(dev, true);

	irq = platform_get_irq_byname(pdev, "mailbox");
	if (irq < 0)
		return irq;
	ret = devm_request_threaded_irq(dev, irq, kepler_mbox_irq, kepler_mbox_thread, 0,
					"kepler-mailbox", k);
	if (ret)
		return ret;
	irq = platform_get_irq_byname(pdev, "active");
	if (irq < 0)
		return irq;
	ret = devm_request_irq(dev, irq, kepler_active_irq, 0, "kepler-active", k);
	if (ret)
		return ret;
	irq = platform_get_irq_byname(pdev, "watchdog");
	if (irq < 0)
		return irq;
	ret = devm_request_irq(dev, irq, kepler_wdt_irq, 0, "kepler-watchdog", k);
	if (ret)
		return ret;

	k->misc.minor = MISC_DYNAMIC_MINOR;
	k->misc.name = "gnss_ipc";
	k->misc.fops = &kepler_fops;
	k->misc.parent = dev;
	ret = misc_register(&k->misc);
	if (ret)
		return ret;
	k->debugfs = debugfs_create_dir("exynos-kepler", NULL);
	debugfs_create_file("capture", 0400, k->debugfs, k, &kepler_capture_fops);
	dev_info(dev, "GNSS core, shared memory at %pad\n", &k->mem_dma);
	return 0;
}

static void kepler_remove(struct platform_device *pdev)
{
	struct kepler *k = platform_get_drvdata(pdev);

	debugfs_remove_recursive(k->debugfs);
	misc_deregister(&k->misc);
	mutex_lock(&k->lock);
	kepler_hold_reset(k);	/* it must not write to memory given back */
	mutex_unlock(&k->lock);
	skb_queue_purge(&k->rxq);
}

static const struct of_device_id kepler_of_match[] = {
	{ .compatible = "samsung,exynos7870-gnss" },
	{ }
};
MODULE_DEVICE_TABLE(of, kepler_of_match);

static struct platform_driver kepler_driver = {
	.probe = kepler_probe,
	.remove = kepler_remove,
	.driver = {
		.name = "exynos-kepler",
		.of_match_table = kepler_of_match,
	},
};
module_platform_driver(kepler_driver);

MODULE_DESCRIPTION("Samsung Exynos 7870 GNSS coprocessor");
MODULE_LICENSE("GPL");
