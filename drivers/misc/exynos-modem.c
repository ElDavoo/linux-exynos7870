// SPDX-License-Identifier: GPL-2.0-only
/*
 * Modem of the Samsung Exynos 7870 (Shannon SS315AP)
 *
 * The modem runs from reserved DRAM. The secure firmware checks the image
 * there and owns the power control. A user space loader starts the modem
 * through /dev/exynos-modem, which maps the memory and passes the few allowed
 * secure calls and the mailbox on. It then hands over the shared memory.
 *
 * From there the last 4 MiB hold two pairs of rings, for control messages
 * (FMT) and for everything else (RAW). Each SIPC5 frame has a channel number.
 * As in the vendor kernel, a channel is a character device (umts_ipc0 for the
 * radio interface layer, umts_rfs0 for the settings of the modem...) or one of
 * the raw IP interfaces rmnet0-7.
 *
 * The GNSS core needs the modem running too: they share the radio chip.
 */
#include <linux/arm-smccc.h>
#include <linux/delay.h>
#include <linux/if_arp.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/ip.h>
#include <linux/miscdevice.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/netdevice.h>
#include <linux/of.h>
#include <linux/of_reserved_mem.h>
#include <linux/platform_device.h>
#include <linux/pm_wakeup.h>
#include <linux/poll.h>
#include <linux/skbuff.h>
#include <linux/uaccess.h>
#include <net/ip.h>

#define SMC_CP			0x82000700
#define SMC_SSS_CLK		0x82001011

#define MBOX_INTCR0		0x0c
#define MBOX_INTSR0		0x14
#define MBOX_INTGR1		0x1c
#define MBOX_INTCR1		0x20
#define MBOX_ISSR(n)		(0x80 + 4 * (n))

/* shared registers */
#define AP2CP_MSG		0
#define CP2AP_MSG		1

/* values of the message registers */
#define MSG_VALID		BIT(7)
#define MSG_CMD			BIT(6)
#define MSG_REQ_ACK_FMT		BIT(5)
#define MSG_REQ_ACK_RAW		BIT(4)
#define MSG_RES_ACK_FMT		BIT(3)
#define MSG_RES_ACK_RAW		BIT(2)
#define MSG_SEND_FMT		BIT(1)
#define MSG_SEND_RAW		BIT(0)
#define CMD_INIT_END		0x02
#define CMD_CRASH_RESET		0x07
#define CMD_PHONE_START		0x08
#define CMD_CRASH_EXIT		0x09

/* shared memory, at the end of that of the modem */
#define SHM_SIZE		0x400000
#define SHM_MAGIC		0xaa
#define FMT_SIZE		0x1000
#define RAW_TX_SIZE		0x1fd000
#define RAW_RX_SIZE		0x200000

struct cp_map {
	__le32 magic, access;
	__le32 fmt_tx_head, fmt_tx_tail, fmt_rx_head, fmt_rx_tail;
	__le32 raw_tx_head, raw_tx_tail, raw_rx_head, raw_rx_tail;
};

struct cp_ring {
	__le32 *head, *tail;
	u8 *buf;
	u32 size;
	spinlock_t lock;	/* of the writers */
};

/*
 * SIPC5 frame: configuration, channel, length with the header, then maybe the
 * upper half of the length or, for a part of a message, its ID
 */
#define SIPC5_START		0xf8
#define SIPC5_START_MASK	0xf8
#define SIPC5_PADDED		BIT(2)
#define SIPC5_EXT		BIT(1)
#define SIPC5_CTL		BIT(0)
#define SIPC5_HDR		4
#define SIPC5_MORE		BIT(7)
#define SIPC5_ALIGN		8

/* states, as user space of the vendor knows them */
enum cp_state { CP_OFFLINE = 0, CP_CRASH_EXIT = 2, CP_BOOTING = 3, CP_ONLINE = 4 };
#define IOCTL_MODEM_STATUS	_IO('o', 0x27)

/* for the loader */
struct cp_smc { u32 id, a1, a2, a3; s32 ret; };
struct cp_mbox { u32 reg, val; };
#define CP_IOC_SMC		_IOWR('P', 1, struct cp_smc)
#define CP_IOC_MBOX_GET		_IOWR('P', 2, struct cp_mbox)
#define CP_IOC_MBOX_SET		_IOW('P', 3, struct cp_mbox)
#define CP_IOC_RING		_IOW('P', 4, u32)
#define CP_IOC_SERVE		_IO('P', 5)
/* events it reads: the raised mailbox interrupts until CP_IOC_SERVE, and */
#define EV_ONLINE		BIT(28)
#define EV_CRASH		BIT(29)
#define EV_ACTIVE		BIT(30)
#define EV_WDT			BIT(31)

struct cp_chan {
	const char *name;
	u8 id;
	struct miscdevice misc;
	struct sk_buff_head rxq;
	wait_queue_head_t wq;
	atomic_t users;
	struct sk_buff **parts;	/* messages in several frames, by ID */
};

#define CP_RXQ_MAX		1024

static bool cp_chan_fmt(u8 id)
{
	return id >= 235 && id <= 244;
}

static struct cp_chan chans[] = {
	{ .name = "umts_ipc0", .id = 235 },
	{ .name = "umts_rfs0", .id = 245 },
	{ .name = "umts_ipc1", .id = 236 },
	{ .name = "umts_csd", .id = 1 },
	{ .name = "umts_router", .id = 25 },
	{ .name = "umts_dm0", .id = 28 },
	{ .name = "umts_boot0", .id = 215 },
};

#define NET_FIRST		10
#define NET_COUNT		8

static void __iomem *mbox;
static struct reserved_mem *cp_mem, *cp_sysram;
static struct cp_map *map;
static struct cp_ring fmt_tx, fmt_rx, raw_tx, raw_rx;
static struct net_device *nets[NET_COUNT];
static enum cp_state state;
static bool serving;
static atomic_t events = ATOMIC_INIT(0);
static atomic_t msgs = ATOMIC_INIT(0);		/* flags raised, not handled yet */
static atomic_t cmds = ATOMIC_INIT(0);		/* commands likewise, by number */
static DECLARE_WAIT_QUEUE_HEAD(wq);
static DECLARE_WAIT_QUEUE_HEAD(tx_wq);

static void cp_event(u32 e)
{
	atomic_or(e, &events);
	wake_up(&wq);
}

static void cp_msg(u32 val)
{
	writel(MSG_VALID | val, mbox + MBOX_ISSR(AP2CP_MSG));
	wmb();	/* the message before the interrupt */
	writel(BIT(0), mbox + MBOX_INTGR1);
}

/* There is one register for all messages: always tell about both rings */
static void cp_kick(u32 flags)
{
	if (READ_ONCE(*fmt_tx.head) != READ_ONCE(*fmt_tx.tail))
		flags |= MSG_SEND_FMT;
	if (READ_ONCE(*raw_tx.head) != READ_ONCE(*raw_tx.tail))
		flags |= MSG_SEND_RAW;
	if (flags)
		cp_msg(flags);
}

static void ring_put(struct cp_ring *r, u32 *pos, const void *data, u32 len)
{
	u32 first = min(len, r->size - *pos);

	memcpy(r->buf + *pos, data, first);
	memcpy(r->buf, data + first, len - first);
	*pos = (*pos + len) % r->size;
}

static void ring_get(struct cp_ring *r, u32 pos, void *data, u32 len)
{
	u32 first;

	pos %= r->size;
	first = min(len, r->size - pos);
	memcpy(data, r->buf + pos, first);
	memcpy(data + first, r->buf, len - first);
}

/* Queue a frame; -ENOSPC if the modem has to make room first */
static int cp_send(u8 id, const void *data, u32 len)
{
	struct cp_ring *r = cp_chan_fmt(id) ? &fmt_tx : &raw_tx;
	u32 total = SIPC5_HDR + len, padded = ALIGN(total, SIPC5_ALIGN);
	u8 hdr[SIPC5_HDR] = { SIPC5_START | SIPC5_PADDED, id, total, total >> 8 };
	static const u8 zero[SIPC5_ALIGN];
	unsigned long flags;
	u32 head, tail;

	if (state != CP_ONLINE)
		return -EPERM;
	if (total > U16_MAX || padded >= r->size)
		return -EMSGSIZE;

	spin_lock_irqsave(&r->lock, flags);
	head = le32_to_cpu(READ_ONCE(*r->head));
	tail = le32_to_cpu(READ_ONCE(*r->tail));
	if (head >= r->size || tail >= r->size) {
		spin_unlock_irqrestore(&r->lock, flags);
		return -EIO;
	}
	if ((tail + r->size - head - 1) % r->size < padded) {
		spin_unlock_irqrestore(&r->lock, flags);
		cp_kick(r == &fmt_tx ? MSG_REQ_ACK_FMT : MSG_REQ_ACK_RAW);
		return -ENOSPC;
	}
	ring_put(r, &head, hdr, sizeof(hdr));
	ring_put(r, &head, data, len);
	ring_put(r, &head, zero, padded - total);
	wmb();	/* the frame before the pointer */
	WRITE_ONCE(*r->head, cpu_to_le32(head));
	spin_unlock_irqrestore(&r->lock, flags);

	cp_kick(0);
	return 0;
}

/* Put the parts of a message together; NULL until it is complete */
static struct sk_buff *cp_gather(struct cp_chan *c, struct sk_buff *skb, u8 ctl)
{
	u8 id = ctl & ~SIPC5_MORE;
	struct sk_buff *all = c->parts ? c->parts[id] : NULL;

	if (!c->parts)
		return skb;
	if (all) {
		if (skb_tailroom(all) < skb->len &&
		    pskb_expand_head(all, 0, skb->len + SZ_4K, GFP_KERNEL)) {
			kfree_skb(skb);
			return NULL;
		}
		skb_put_data(all, skb->data, skb->len);
		consume_skb(skb);
		skb = all;
	}
	c->parts[id] = ctl & SIPC5_MORE ? skb : NULL;

	return ctl & SIPC5_MORE ? NULL : skb;
}

static void cp_deliver(u8 id, struct sk_buff *skb, int ctl)
{
	struct net_device *ndev;
	int i;

	if (id >= NET_FIRST && id < NET_FIRST + NET_COUNT) {
		ndev = nets[id - NET_FIRST];
		if (!skb->len || !netif_running(ndev)) {
			dev_core_stats_rx_dropped_inc(ndev);
			kfree_skb(skb);
			return;
		}
		skb->protocol = htons(skb->data[0] >> 4 == 6 ? ETH_P_IPV6 : ETH_P_IP);
		skb->dev = ndev;
		skb_reset_mac_header(skb);
		skb_reset_network_header(skb);
		dev_sw_netstats_rx_add(ndev, skb->len);
		netif_rx(skb);
		return;
	}

	for (i = 0; i < ARRAY_SIZE(chans); i++) {
		struct cp_chan *c = &chans[i];

		if (c->id != id)
			continue;
		if (ctl >= 0)
			skb = cp_gather(c, skb, ctl);
		if (!skb)
			return;
		if (!atomic_read(&c->users) || skb_queue_len(&c->rxq) >= CP_RXQ_MAX)
			break;
		skb_queue_tail(&c->rxq, skb);
		wake_up(&c->wq);
		return;
	}
	kfree_skb(skb);
}

static void cp_drain(struct cp_ring *r)
{
	u32 head = le32_to_cpu(READ_ONCE(*r->head));
	u32 tail = le32_to_cpu(READ_ONCE(*r->tail));

	if (head >= r->size || tail >= r->size)
		return;
	rmb();	/* the pointer before the frames */

	while (head != tail) {
		u32 avail = (head + r->size - tail) % r->size, hlen = SIPC5_HDR, len, total;
		struct sk_buff *skb;
		int ctl = -1;
		u8 h[6];

		ring_get(r, tail, h, sizeof(h));
		len = h[2] | h[3] << 8;
		if ((h[0] & (SIPC5_EXT | SIPC5_CTL)) == (SIPC5_EXT | SIPC5_CTL)) {
			ctl = h[4];
			hlen += 1;
		} else if (h[0] & SIPC5_EXT) {
			len |= (h[4] | h[5] << 8) << 16;
			hlen += 2;
		}
		total = h[0] & SIPC5_PADDED ? ALIGN(len, SIPC5_ALIGN) : len;
		if ((h[0] & SIPC5_START_MASK) != SIPC5_START || len < hlen || total > avail) {
			pr_err_ratelimited("exynos-modem: bad frame %*ph, %u bytes lost\n",
					   (int)sizeof(h), h, avail);
			tail = head;
			break;
		}

		skb = alloc_skb(NET_SKB_PAD + len - hlen, GFP_KERNEL);
		if (skb) {
			skb_reserve(skb, NET_SKB_PAD);
			ring_get(r, tail + hlen, skb_put(skb, len - hlen), len - hlen);
			cp_deliver(h[1], skb, ctl);
		}
		tail = (tail + total) % r->size;
	}
	mb();	/* done with the frames before they are given back */
	WRITE_ONCE(*r->tail, cpu_to_le32(tail));
}

static void cp_set_state(enum cp_state s)
{
	int i;

	WRITE_ONCE(state, s);
	for (i = 0; i < NET_COUNT; i++) {
		if (s == CP_ONLINE)
			netif_carrier_on(nets[i]);
		else
			netif_carrier_off(nets[i]);
	}
	for (i = 0; i < ARRAY_SIZE(chans); i++)
		wake_up(&chans[i].wq);
	wake_up(&tx_wq);
}

static void cp_phone_start(void)
{
	if (state != CP_ONLINE) {
		WRITE_ONCE(map->access, 0);
		WRITE_ONCE(map->magic, 0);
		memset(&map->fmt_tx_head, 0, sizeof(*map) - offsetof(struct cp_map, fmt_tx_head));
		wmb();	/* empty rings before they become valid */
		WRITE_ONCE(map->magic, cpu_to_le32(SHM_MAGIC));
		WRITE_ONCE(map->access, cpu_to_le32(1));
		cp_set_state(CP_ONLINE);
		cp_event(EV_ONLINE);
	}
	/*
	 * The modem repeats its command until it gets the answer, and sends its
	 * first messages right after: wait for somebody to read them.
	 */
	if (atomic_read(&chans[0].users) && atomic_read(&chans[1].users))
		cp_msg(MSG_CMD | CMD_INIT_END);
}

static irqreturn_t cp_mbox_irq(int irq, void *d)
{
	u32 s = readl(mbox + MBOX_INTSR0) & GENMASK(31, 16), val;

	if (!s)
		return IRQ_NONE;
	writel(s, mbox + MBOX_INTCR0);
	if (!serving) {
		cp_event(s >> 16);
		return IRQ_HANDLED;
	}
	if (!(s & BIT(16)))	/* wants a faster memory bus, sleeps... */
		return IRQ_HANDLED;

	val = readl(mbox + MBOX_ISSR(CP2AP_MSG));
	if (!(val & MSG_VALID))
		return IRQ_HANDLED;
	if (val & MSG_CMD)
		atomic_or(BIT(val & 0x1f), &cmds);
	else
		atomic_or(val, &msgs);
	return IRQ_WAKE_THREAD;
}

static irqreturn_t cp_mbox_thread(int irq, void *d)
{
	u32 cmd = atomic_xchg(&cmds, 0), msg = atomic_xchg(&msgs, 0), ack = 0;
	int i;

	if (cmd & BIT(CMD_PHONE_START))
		cp_phone_start();
	if (cmd & (BIT(CMD_CRASH_RESET) | BIT(CMD_CRASH_EXIT))) {
		pr_err("exynos-modem: the modem crashed\n");
		cp_set_state(CP_CRASH_EXIT);
		cp_event(EV_CRASH);
	}
	if (state != CP_ONLINE)
		return IRQ_HANDLED;

	cp_drain(&fmt_rx);
	cp_drain(&raw_rx);
	if (msg & MSG_REQ_ACK_FMT)
		ack |= MSG_RES_ACK_FMT;
	if (msg & MSG_REQ_ACK_RAW)
		ack |= MSG_RES_ACK_RAW;
	if (ack)
		cp_kick(ack);
	if (msg & (MSG_RES_ACK_FMT | MSG_RES_ACK_RAW)) {
		wake_up(&tx_wq);
		for (i = 0; i < NET_COUNT; i++)
			netif_wake_queue(nets[i]);
	}
	return IRQ_HANDLED;
}

/* only the secure firmware can clear these two: report once and mask */
static irqreturn_t cp_fail_irq(int irq, void *d)
{
	disable_irq_nosync(irq);
	return IRQ_WAKE_THREAD;
}

static irqreturn_t cp_fail_thread(int irq, void *d)
{
	if (serving) {
		pr_err("exynos-modem: the modem stopped\n");
		cp_set_state(CP_CRASH_EXIT);
	}
	cp_event((u32)(uintptr_t)d);
	return IRQ_HANDLED;
}

/* Channels */

static struct cp_chan *to_chan(struct file *f)
{
	return container_of(f->private_data, struct cp_chan, misc);
}

static int chan_open(struct inode *inode, struct file *f)
{
	atomic_inc(&to_chan(f)->users);
	return nonseekable_open(inode, f);
}

static int chan_release(struct inode *inode, struct file *f)
{
	struct cp_chan *c = to_chan(f);

	if (atomic_dec_and_test(&c->users))
		skb_queue_purge(&c->rxq);
	return 0;
}

static ssize_t chan_read(struct file *f, char __user *buf, size_t n, loff_t *p)
{
	struct cp_chan *c = to_chan(f);
	struct sk_buff *skb;
	int ret;

	while (!(skb = skb_dequeue(&c->rxq))) {
		if (f->f_flags & O_NONBLOCK)
			return -EAGAIN;
		ret = wait_event_interruptible(c->wq, !skb_queue_empty(&c->rxq));
		if (ret)
			return ret;
	}

	/* a message at a time; the rest stays for the next read */
	n = min_t(size_t, n, skb->len);
	if (copy_to_user(buf, skb->data, n)) {
		skb_queue_head(&c->rxq, skb);
		return -EFAULT;
	}
	skb_pull(skb, n);
	if (skb->len)
		skb_queue_head(&c->rxq, skb);
	else
		consume_skb(skb);
	return n;
}

static ssize_t chan_write(struct file *f, const char __user *buf, size_t n, loff_t *p)
{
	struct cp_chan *c = to_chan(f);
	void *data;
	int ret;

	if (!n || n > SZ_64K - 16)
		return -EMSGSIZE;
	data = memdup_user(buf, n);
	if (IS_ERR(data))
		return PTR_ERR(data);

	while ((ret = cp_send(c->id, data, n)) == -ENOSPC) {
		if (f->f_flags & O_NONBLOCK) {
			ret = -EAGAIN;
			break;
		}
		msleep_interruptible(10);
		if (signal_pending(current)) {
			ret = -ERESTARTSYS;
			break;
		}
	}
	kfree(data);
	return ret ?: n;
}

static __poll_t chan_poll(struct file *f, poll_table *w)
{
	struct cp_chan *c = to_chan(f);
	__poll_t ret = EPOLLOUT | EPOLLWRNORM;

	poll_wait(f, &c->wq, w);
	if (!skb_queue_empty(&c->rxq))
		ret |= EPOLLIN | EPOLLRDNORM;
	if (READ_ONCE(state) == CP_CRASH_EXIT)
		ret |= EPOLLHUP;
	return ret;
}

static long chan_ioctl(struct file *f, unsigned int cmd, unsigned long arg)
{
	return cmd == IOCTL_MODEM_STATUS ? READ_ONCE(state) : -EINVAL;
}

static const struct file_operations chan_fops = {
	.owner = THIS_MODULE,
	.open = chan_open,
	.release = chan_release,
	.read = chan_read,
	.write = chan_write,
	.poll = chan_poll,
	.unlocked_ioctl = chan_ioctl,
	.compat_ioctl = compat_ptr_ioctl,
};

/* Network */

struct cp_net {
	u8 id;
};

static netdev_tx_t net_xmit(struct sk_buff *skb, struct net_device *ndev)
{
	struct cp_net *net = netdev_priv(ndev);
	int ret;

	if (skb_linearize(skb) || (skb->ip_summed == CHECKSUM_PARTIAL && skb_checksum_help(skb))) {
		ret = -ENOMEM;
	} else {
		ret = cp_send(net->id, skb->data, skb->len);
		if (ret == -ENOSPC) {
			netif_stop_queue(ndev);
			return NETDEV_TX_BUSY;
		}
	}
	if (ret)
		dev_core_stats_tx_dropped_inc(ndev);
	else
		dev_sw_netstats_tx_add(ndev, 1, skb->len);
	dev_kfree_skb_any(skb);
	return NETDEV_TX_OK;
}

static int net_open(struct net_device *ndev)
{
	netif_start_queue(ndev);
	return 0;
}

static int net_stop(struct net_device *ndev)
{
	netif_stop_queue(ndev);
	return 0;
}

static const struct net_device_ops net_ops = {
	.ndo_open = net_open,
	.ndo_stop = net_stop,
	.ndo_start_xmit = net_xmit,
};

static void net_setup(struct net_device *ndev)
{
	ndev->netdev_ops = &net_ops;
	ndev->type = ARPHRD_RAWIP;
	ndev->flags = IFF_POINTOPOINT | IFF_NOARP | IFF_MULTICAST;
	ndev->mtu = ETH_DATA_LEN;
	ndev->min_mtu = IPV4_MIN_MTU;
	ndev->max_mtu = ETH_DATA_LEN;
	ndev->tx_queue_len = 1000;
	ndev->watchdog_timeo = 5 * HZ;
	ndev->pcpu_stat_type = NETDEV_PCPU_STAT_TSTATS;
	ndev->needs_free_netdev = false;
}

/* Loader */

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
		if (copy_from_user(&m, u, sizeof(m)))
			return -EFAULT;
		if (m.reg > 63)
			return -EINVAL;
		m.val = readl(mbox + MBOX_ISSR(m.reg));
		return copy_to_user(u, &m, sizeof(m)) ? -EFAULT : 0;
	case CP_IOC_MBOX_SET:
		if (copy_from_user(&m, u, sizeof(m)))
			return -EFAULT;
		if (m.reg > 63)
			return -EINVAL;
		writel(m.val, mbox + MBOX_ISSR(m.reg));
		return 0;
	case CP_IOC_RING:
		if (get_user(v, (u32 __user *)u))
			return -EFAULT;
		if (v > 15)
			return -EINVAL;
		wmb();	/* the shared memory before the interrupt */
		writel(BIT(v), mbox + MBOX_INTGR1);
		return 0;
	case CP_IOC_SERVE:
		if (serving)
			return -EBUSY;
		cp_set_state(CP_BOOTING);
		/* pairs with the interrupt handler */
		smp_store_mb(serving, true);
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

static void ring_init(struct cp_ring *r, __le32 *head, __le32 *tail, u32 off, u32 size)
{
	r->head = head;
	r->tail = tail;
	r->buf = (u8 *)map + off;
	r->size = size;
	spin_lock_init(&r->lock);
}

static struct reserved_mem *cp_region(struct device *dev, int i)
{
	struct device_node *np = of_parse_phandle(dev->of_node, "memory-region", i);
	struct reserved_mem *mem = np ? of_reserved_mem_lookup(np) : NULL;

	of_node_put(np);
	return mem;
}

static int cp_irq(struct platform_device *pdev, const char *name, irq_handler_t hard,
		  irq_handler_t thread, void *data)
{
	int irq = platform_get_irq_byname(pdev, name), ret;

	if (irq < 0)
		return irq;
	ret = devm_request_threaded_irq(&pdev->dev, irq, hard, thread, 0,
					devm_kasprintf(&pdev->dev, GFP_KERNEL, "modem %s", name),
					data);
	return ret ?: irq;
}

static void cp_unregister(void *d)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(chans); i++)
		if (chans[i].misc.this_device)
			misc_deregister(&chans[i].misc);
	for (i = 0; i < NET_COUNT; i++) {
		if (nets[i] && nets[i]->reg_state == NETREG_REGISTERED)
			unregister_netdev(nets[i]);
		if (nets[i])
			free_netdev(nets[i]);
	}
}

static int cp_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct cp_net *net;
	int i, ret;

	cp_mem = cp_region(dev, 0);
	cp_sysram = cp_region(dev, 1);
	if (!cp_mem || !cp_sysram || cp_mem->size < SHM_SIZE)
		return dev_err_probe(dev, -EINVAL, "no reserved memory\n");

	mbox = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(mbox))
		return PTR_ERR(mbox);
	map = devm_memremap(dev, cp_mem->base + cp_mem->size - SHM_SIZE, SHM_SIZE, MEMREMAP_WC);
	if (IS_ERR(map))
		return PTR_ERR(map);
	ring_init(&fmt_tx, &map->fmt_tx_head, &map->fmt_tx_tail, FMT_SIZE, FMT_SIZE);
	ring_init(&fmt_rx, &map->fmt_rx_head, &map->fmt_rx_tail, 2 * FMT_SIZE, FMT_SIZE);
	ring_init(&raw_tx, &map->raw_tx_head, &map->raw_tx_tail, 3 * FMT_SIZE, RAW_TX_SIZE);
	ring_init(&raw_rx, &map->raw_rx_head, &map->raw_rx_tail, 3 * FMT_SIZE + RAW_TX_SIZE,
		  RAW_RX_SIZE);

	ret = devm_add_action(dev, cp_unregister, NULL);
	if (ret)
		return ret;
	for (i = 0; i < ARRAY_SIZE(chans); i++) {
		struct cp_chan *c = &chans[i];

		skb_queue_head_init(&c->rxq);
		init_waitqueue_head(&c->wq);
		if (cp_chan_fmt(c->id)) {
			c->parts = devm_kcalloc(dev, 128, sizeof(*c->parts), GFP_KERNEL);
			if (!c->parts)
				return -ENOMEM;
		}
	}
	for (i = 0; i < NET_COUNT; i++) {
		nets[i] = alloc_netdev(sizeof(*net), "rmnet%d", NET_NAME_ENUM, net_setup);
		if (!nets[i])
			return -ENOMEM;
		net = netdev_priv(nets[i]);
		net->id = NET_FIRST + i;
		SET_NETDEV_DEV(nets[i], dev);
		netif_carrier_off(nets[i]);
	}

	writel(0xffff, mbox + MBOX_INTCR1);
	ret = cp_irq(pdev, "mailbox", cp_mbox_irq, cp_mbox_thread, &events);
	if (ret < 0)
		return ret;
	/* calls and messages wake the device up */
	ret = devm_device_init_wakeup(dev);
	if (!ret)
		enable_irq_wake(platform_get_irq_byname(pdev, "mailbox"));
	ret = cp_irq(pdev, "active", cp_fail_irq, cp_fail_thread, (void *)(uintptr_t)EV_ACTIVE);
	if (ret < 0)
		return ret;
	ret = cp_irq(pdev, "watchdog", cp_fail_irq, cp_fail_thread, (void *)(uintptr_t)EV_WDT);
	if (ret < 0)
		return ret;

	for (i = 0; i < NET_COUNT; i++) {
		ret = register_netdev(nets[i]);
		if (ret)
			return ret;
	}
	for (i = 0; i < ARRAY_SIZE(chans); i++) {
		struct miscdevice *m = &chans[i].misc;

		m->minor = MISC_DYNAMIC_MINOR;
		m->name = chans[i].name;
		m->fops = &chan_fops;
		m->mode = 0660;
		m->parent = dev;
		ret = misc_register(m);
		if (ret) {
			m->this_device = NULL;
			return ret;
		}
	}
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

MODULE_DESCRIPTION("Samsung Exynos 7870 modem");
MODULE_LICENSE("GPL");
