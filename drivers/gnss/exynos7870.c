// SPDX-License-Identifier: GPL-2.0-only
/*
 * GNSS receiver built into the Samsung Exynos 7870
 *
 * The core sits next to the modem, with its own power control in the PMU, its
 * own mailbox and its own 4 MiB window of DRAM: the first 2 MiB hold the
 * firmware, then come the receive and transmit rings, 1 MiB each. Ring
 * pointers and the commands of the boot ROM travel in the mailbox registers.
 * The messages in the rings frame themselves ("BETP": a0 a3 ... b0 b3).
 *
 * It receives through the radio chip of the modem, which has to be running.
 */

#include <linux/bitfield.h>
#include <linux/completion.h>
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/firmware.h>
#include <linux/gnss.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/mfd/syscon.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_reserved_mem.h>
#include <linux/platform_device.h>
#include <linux/pm_wakeup.h>
#include <linux/regmap.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/unaligned.h>

/* PMU */
#define PMU_GNSS_CTRL_NS		0x0040
#define  GNSS_PWRON			BIT(1)
#define  GNSS_RESET_SET			BIT(2)
#define  GNSS_ACTIVE_REQ_CLR		BIT(6)
#define  GNSS_RESET_REQ_CLR		BIT(8)
#define  GNSS_WAKEUP_REQ_CLR		BIT(15)
#define PMU_GNSS_CTRL_S			0x0044
#define  GNSS_START			BIT(3)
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
#define MBOX_INTSR0			0x14
#define MBOX_INTGR1			0x1c
#define MBOX_INTCR1			0x20
#define MBOX_ISSR(n)			(0x80 + 4 * (n))

/* interrupts to the GNSS core */
#define AP2GNSS_BCMD			0
#define AP2GNSS_IPC_MSG			2
#define AP2GNSS_ACK_WAKE_SET		3
/* interrupts from the GNSS core */
#define GNSS2AP_BCMD			0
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

/* commands of the boot ROM */
#define BCMD_LOAD_DONE			1
#define BCMD_BRANCH			4		/* flag: does not answer */
#define BCMD_BOOT_INIT			0x21
#define BCMD_CHIP_ID			0x22
#define BCMD_TIMEOUT_MS			200
#define BCMD_RET_MAGIC			0xff
#define CHIP_ID_K140			0x03440411
#define FIRMWARE_ADDR			0x50000000	/* as the core sees it */

#define IPC_MSG_DOORBELL		0x82
#define MAX_FAULT_IRQS			8

#define GNSS_MEM_TOTAL			SZ_4M
#define GNSS_FW_SIZE			SZ_2M
#define GNSS_RX_OFFSET			SZ_2M
#define GNSS_TX_OFFSET			(SZ_2M + SZ_1M)
#define GNSS_RING_SIZE			SZ_1M

/* link header, little endian, frames padded to 4 bytes */
#define LINK_START			0xabcd
#define LINK_SINGLE			0xc000

/* a BETP message: 8 bytes before the payload, a checksum and an end mark after it */
#define BETP_OVERHEAD			14
#define GNSS_MAX_MSG			SZ_32K
struct link_header {
	__le16 start;
	__le16 seq;
	__le16 frag;
	__le16 len;		/* header included, padding not */
	u8 ch;
	u8 ch_seq;
	__le16 reserved;
} __packed;

struct exynos_gnss {
	struct device *dev;
	struct gnss_device *gdev;
	struct regmap *pmu;
	void __iomem *mbox;
	void *mem;
	dma_addr_t mem_dma;
	const char *firmware;

	struct mutex lock;		/* TX ring against power changes */
	void *tx;			/* link header and the message being written */
	size_t tx_len;			/* how much of that message is there */
	struct completion bcmd_done;
	bool running;
	bool faulted;
	int fault_irqs;
	int mbox_irq;
	u16 seq;
	u8 ch_seq;
	u8 msg[SZ_64K];			/* one received message */
};

static u32 mbox_get(struct exynos_gnss *g, int n)
{
	return readl(g->mbox + MBOX_ISSR(n));
}

static void mbox_set(struct exynos_gnss *g, int n, u32 val)
{
	writel(val, g->mbox + MBOX_ISSR(n));
}

static void mbox_ring(struct exynos_gnss *g, int irq)
{
	writel(BIT(irq), g->mbox + MBOX_INTGR1);
}

/* ---- power ---- */

static void exynos_gnss_pmu_init(struct exynos_gnss *g)
{
	regmap_update_bits(g->pmu, PMU_GNSS2AP_MEM_CONFIG, GNSS_MEM_SIZE | GNSS_MEM_BASE,
			   FIELD_PREP(GNSS_MEM_SIZE, GNSS_MEM_TOTAL / SZ_4M) |
			   FIELD_PREP(GNSS_MEM_BASE, g->mem_dma / SZ_4M));
	regmap_write(g->pmu, PMU_GNSS2AP_MIF0_ACCESS, 0);
	regmap_write(g->pmu, PMU_GNSS2AP_MIF1_ACCESS, 0);
	regmap_write(g->pmu, PMU_GNSS2AP_PERI_ACCESS_WIN, 0);
}

static void exynos_gnss_power_off(struct exynos_gnss *g)
{
	if (!g->running)
		return;

	/* the receive thread gives up, then nothing touches the ring */
	WRITE_ONCE(g->running, false);
	synchronize_irq(g->mbox_irq);

	guard(mutex)(&g->lock);

	regmap_write(g->pmu, PMU_CENTRAL_SEQ_GNSS_CONFIG, 0);
	regmap_write(g->pmu, PMU_RESET_AHEAD_GNSS_SYS_PWR, 0);
	regmap_write(g->pmu, PMU_CLEANY_BUS_SYS_PWR, 0);
	regmap_write(g->pmu, PMU_LOGIC_RESET_GNSS_SYS_PWR, 0);
	regmap_write(g->pmu, PMU_TCXO_GATE_GNSS_SYS_PWR, 0);
	regmap_write(g->pmu, PMU_RESET_ASB_GNSS_SYS_PWR, 0);
	regmap_update_bits(g->pmu, PMU_GNSS_CTRL_NS, GNSS_RESET_SET, GNSS_RESET_SET);
	usleep_range(80, 100);
	writel(readl(g->mbox + MBOX_MCUCTRL) | MBOX_SW_RESET, g->mbox + MBOX_MCUCTRL);
	udelay(5);
}

/* A command for the boot ROM, which takes it when the core starts */
static int exynos_gnss_bcmd(struct exynos_gnss *g, u16 flags, u16 cmd, u32 param1,
			    u32 param2, u32 *ret)
{
	reinit_completion(&g->bcmd_done);
	if (!g->running) {
		mbox_set(g, REG_RX_HEAD, 0);
		mbox_set(g, REG_RX_TAIL, 0);
		mbox_set(g, REG_TX_HEAD, 0);
		mbox_set(g, REG_TX_TAIL, 0);
	}

	mbox_set(g, REG_BCMD_CTRL(0), flags << 16 | cmd);
	mbox_set(g, REG_BCMD_CTRL(1), param1);
	mbox_set(g, REG_BCMD_CTRL(2), param2);
	mbox_set(g, REG_BCMD_CTRL(3), BCMD_RET_MAGIC);
	mbox_ring(g, AP2GNSS_BCMD);

	if (!g->running) {
		g->running = true;
		regmap_update_bits(g->pmu, PMU_GNSS_CTRL_NS, GNSS_PWRON, GNSS_PWRON);
		regmap_update_bits(g->pmu, PMU_GNSS_CTRL_S, GNSS_START, GNSS_START);
	}

	if (flags & BCMD_BRANCH)
		return 0;
	if (!wait_for_completion_timeout(&g->bcmd_done, msecs_to_jiffies(BCMD_TIMEOUT_MS))) {
		dev_err(g->dev, "boot command %#x timed out\n", cmd);
		return -ETIMEDOUT;
	}
	if (ret)
		*ret = mbox_get(g, REG_BCMD_CTRL(3));
	return 0;
}

static int exynos_gnss_boot(struct exynos_gnss *g)
{
	const struct firmware *fw;
	u32 id = 0;
	int ret;

	ret = request_firmware(&fw, g->firmware, g->dev);
	if (ret)
		return ret;
	if (fw->size > GNSS_FW_SIZE) {
		ret = -EFBIG;
		goto out;
	}

	/* after a crash the crystal needs a pause */
	msleep(g->faulted ? 1500 : 30);
	g->faulted = false;

	ret = exynos_gnss_bcmd(g, 0, BCMD_BOOT_INIT, 0, 0, NULL);
	if (!ret)
		ret = exynos_gnss_bcmd(g, 0, BCMD_CHIP_ID, 0, 0, &id);
	if (ret)
		goto out;
	if (id != CHIP_ID_K140)
		dev_warn(g->dev, "unknown core %#x\n", id);

	memcpy(g->mem, fw->data, fw->size);
	dma_wmb();
	ret = exynos_gnss_bcmd(g, BCMD_BRANCH, BCMD_LOAD_DONE, FIRMWARE_ADDR, fw->size, NULL);
out:
	release_firmware(fw);
	return ret;
}

/* ---- receive ---- */

static void ring_read(void *dst, const void *ring, u32 pos, u32 len)
{
	u32 first = min(len, GNSS_RING_SIZE - pos);

	memcpy(dst, ring + pos, first);
	memcpy(dst + first, ring, len - first);
}

/*
 * The GNSS core keeps only 4 KiB for the reader: wait for it in place of
 * losing data, while the ring holds up to 1 MiB.
 */
static void exynos_gnss_deliver(struct exynos_gnss *g, const u8 *buf, size_t len)
{
	int tries = 100;

	while (len && READ_ONCE(g->running)) {
		int n = gnss_insert_raw(g->gdev, buf, len);

		buf += n;
		len -= n;
		if (!len)
			return;
		if (!tries--) {
			dev_warn_ratelimited(g->dev, "nobody reads, data dropped\n");
			return;
		}
		usleep_range(5000, 10000);
	}
}

static irqreturn_t exynos_gnss_receive(int irq, void *data)
{
	struct exynos_gnss *g = data;
	const void *ring = g->mem + GNSS_RX_OFFSET;
	u32 head = mbox_get(g, REG_RX_HEAD), tail = mbox_get(g, REG_RX_TAIL);

	if (head >= GNSS_RING_SIZE || tail >= GNSS_RING_SIZE) {
		dev_err_ratelimited(g->dev, "bad receive pointers %#x %#x\n", head, tail);
		return IRQ_HANDLED;
	}
	dma_rmb();
	while (head != tail) {
		u32 avail = (head - tail) & (GNSS_RING_SIZE - 1);
		struct link_header hdr;
		u32 len, total;

		if (avail < sizeof(hdr))
			goto resync;
		ring_read(&hdr, ring, tail, sizeof(hdr));
		len = le16_to_cpu(hdr.len);
		total = ALIGN(len, 4);
		if (le16_to_cpu(hdr.start) != LINK_START || len < sizeof(hdr) || total > avail)
			goto resync;

		len -= sizeof(hdr);
		ring_read(g->msg, ring, (tail + sizeof(hdr)) & (GNSS_RING_SIZE - 1), len);
		exynos_gnss_deliver(g, g->msg, len);
		tail = (tail + total) & (GNSS_RING_SIZE - 1);
	}
	mbox_set(g, REG_RX_TAIL, tail);
	return IRQ_HANDLED;
resync:
	dev_err_ratelimited(g->dev, "bad frame at %#x, head %#x\n", tail, head);
	mbox_set(g, REG_RX_TAIL, head);
	return IRQ_HANDLED;
}

static irqreturn_t exynos_gnss_mbox_irq(int irq, void *data)
{
	struct exynos_gnss *g = data;
	u32 stat = readl(g->mbox + MBOX_INTSR0) & GENMASK(31, 16);

	if (!stat)
		return IRQ_NONE;
	writel(stat, g->mbox + MBOX_INTCR0);
	stat >>= 16;

	if (stat & BIT(GNSS2AP_BCMD))
		complete(&g->bcmd_done);
	if (stat & (BIT(GNSS2AP_WAKE) | BIT(GNSS2AP_REQ_WAKE_CLR))) {
		if (stat & BIT(GNSS2AP_WAKE))
			mbox_ring(g, AP2GNSS_ACK_WAKE_SET);
		regmap_update_bits(g->pmu, PMU_GNSS_CTRL_NS, GNSS_WAKEUP_REQ_CLR,
				   GNSS_WAKEUP_REQ_CLR);
	}
	if (stat & BIT(GNSS2AP_IPC_MSG)) {
		pm_wakeup_event(g->dev, 500);
		return IRQ_WAKE_THREAD;
	}
	return IRQ_HANDLED;
}

/* The core stopped: "active" when it hangs, the watchdog when it dies */
static irqreturn_t exynos_gnss_fault(struct exynos_gnss *g, int irq, u32 clear,
				     const char *what)
{
	dev_err(g->dev, "%s interrupt: the core has stopped\n", what);
	regmap_update_bits(g->pmu, PMU_GNSS_CTRL_NS, clear, clear);
	g->faulted = true;
	/* do not let a line that does not clear lock up the CPU */
	if (++g->fault_irqs == MAX_FAULT_IRQS) {
		dev_err(g->dev, "too many, disabling it\n");
		disable_irq_nosync(irq);
	}
	return IRQ_HANDLED;
}

static irqreturn_t exynos_gnss_active_irq(int irq, void *data)
{
	return exynos_gnss_fault(data, irq, GNSS_ACTIVE_REQ_CLR, "active");
}

static irqreturn_t exynos_gnss_wdt_irq(int irq, void *data)
{
	return exynos_gnss_fault(data, irq, GNSS_RESET_REQ_CLR, "watchdog");
}

/* ---- GNSS subsystem ---- */

static int exynos_gnss_open(struct gnss_device *gdev)
{
	struct exynos_gnss *g = gnss_get_drvdata(gdev);
	int ret;

	g->tx_len = 0;
	ret = exynos_gnss_boot(g);
	if (ret)
		exynos_gnss_power_off(g);
	return ret;
}

static void exynos_gnss_close(struct gnss_device *gdev)
{
	exynos_gnss_power_off(gnss_get_drvdata(gdev));
}

/* One message goes into the ring as one frame */
static int exynos_gnss_send(struct exynos_gnss *g)
{
	size_t total = ALIGN(sizeof(struct link_header) + g->tx_len, 4);
	void *ring = g->mem + GNSS_TX_OFFSET;
	struct link_header *hdr = g->tx;
	u32 head, tail, first;

	head = mbox_get(g, REG_TX_HEAD);
	tail = mbox_get(g, REG_TX_TAIL);
	if (!g->running || head >= GNSS_RING_SIZE || tail >= GNSS_RING_SIZE ||
	    ((tail - head - 1) & (GNSS_RING_SIZE - 1)) < total)
		return -EIO;

	hdr->start = cpu_to_le16(LINK_START);
	hdr->seq = cpu_to_le16(++g->seq);
	hdr->frag = cpu_to_le16(LINK_SINGLE);
	hdr->len = cpu_to_le16(sizeof(*hdr) + g->tx_len);
	hdr->ch_seq = ++g->ch_seq;
	first = min_t(u32, total, GNSS_RING_SIZE - head);
	memcpy(ring + head, hdr, first);
	memcpy(ring, g->tx + first, total - first);
	dma_wmb();
	mbox_set(g, REG_TX_HEAD, (head + total) & (GNSS_RING_SIZE - 1));
	mbox_set(g, REG_TX_IPC_MSG, IPC_MSG_DOORBELL);
	mbox_ring(g, AP2GNSS_IPC_MSG);
	return 0;
}

/*
 * The core takes a BETP message only as a whole, and the GNSS core hands a long
 * write over in pieces: collect them up to the length that the message states.
 */
static int exynos_gnss_write_raw(struct gnss_device *gdev, const unsigned char *buf,
				 size_t count)
{
	struct exynos_gnss *g = gnss_get_drvdata(gdev);
	u8 *msg = g->tx + sizeof(struct link_header);
	int ret;

	guard(mutex)(&g->lock);
	if (count > GNSS_MAX_MSG - g->tx_len) {
		g->tx_len = 0;
		return -EMSGSIZE;
	}
	memcpy(msg + g->tx_len, buf, count);
	g->tx_len += count;

	if (g->tx_len < 4)
		return count;
	if (msg[0] != 0xa0 || msg[1] != 0xa3) {
		g->tx_len = 0;
		return -EINVAL;
	}
	if (g->tx_len < get_unaligned_le16(msg + 2) + BETP_OVERHEAD)
		return count;

	ret = exynos_gnss_send(g);
	g->tx_len = 0;
	return ret ?: count;
}

static const struct gnss_operations exynos_gnss_ops = {
	.open = exynos_gnss_open,
	.close = exynos_gnss_close,
	.write_raw = exynos_gnss_write_raw,
};

/* ---- probe ---- */

static int exynos_gnss_get_memory(struct exynos_gnss *g)
{
	struct device_node *np = of_parse_phandle(g->dev->of_node, "memory-region", 0);
	struct reserved_mem *rmem = np ? of_reserved_mem_lookup(np) : NULL;

	of_node_put(np);
	if (!rmem || rmem->size < GNSS_MEM_TOTAL || !IS_ALIGNED(rmem->base, SZ_4M))
		return -EINVAL;
	g->mem_dma = rmem->base;
	g->mem = devm_memremap(g->dev, rmem->base, GNSS_MEM_TOTAL, MEMREMAP_WC);
	return PTR_ERR_OR_ZERO(g->mem);
}

static int exynos_gnss_request_irq(struct platform_device *pdev, const char *name,
				   irq_handler_t handler, irq_handler_t thread,
				   struct exynos_gnss *g)
{
	int irq = platform_get_irq_byname(pdev, name);
	int ret;

	if (irq < 0)
		return irq;
	ret = devm_request_threaded_irq(&pdev->dev, irq, handler, thread, 0,
					dev_name(&pdev->dev), g);
	return ret ?: irq;
}

static int exynos_gnss_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct exynos_gnss *g;
	int ret;

	g = devm_kzalloc(dev, sizeof(*g), GFP_KERNEL);
	if (!g)
		return -ENOMEM;
	g->dev = dev;
	mutex_init(&g->lock);
	init_completion(&g->bcmd_done);
	platform_set_drvdata(pdev, g);
	g->tx = devm_kzalloc(dev, ALIGN(sizeof(struct link_header) + GNSS_MAX_MSG, 4), GFP_KERNEL);
	if (!g->tx)
		return -ENOMEM;

	ret = of_property_read_string(dev->of_node, "firmware-name", &g->firmware);
	if (ret)
		return dev_err_probe(dev, ret, "no firmware-name\n");
	g->mbox = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(g->mbox))
		return PTR_ERR(g->mbox);
	g->pmu = syscon_regmap_lookup_by_phandle(dev->of_node, "samsung,pmu-syscon");
	if (IS_ERR(g->pmu))
		return dev_err_probe(dev, PTR_ERR(g->pmu), "no PMU\n");
	ret = exynos_gnss_get_memory(g);
	if (ret)
		return dev_err_probe(dev, ret, "no memory region\n");
	memset(g->mem, 0, GNSS_MEM_TOTAL);

	g->gdev = gnss_allocate_device(dev);
	if (!g->gdev)
		return -ENOMEM;
	g->gdev->ops = &exynos_gnss_ops;
	g->gdev->type = GNSS_TYPE_BETP;
	gnss_set_drvdata(g->gdev, g);

	writel(0xffff, g->mbox + MBOX_INTCR1);
	exynos_gnss_pmu_init(g);
	device_init_wakeup(dev, true);

	ret = exynos_gnss_request_irq(pdev, "mailbox", exynos_gnss_mbox_irq,
				      exynos_gnss_receive, g);
	if (ret < 0)
		goto err_put;
	g->mbox_irq = ret;
	ret = exynos_gnss_request_irq(pdev, "active", exynos_gnss_active_irq, NULL, g);
	if (ret < 0)
		goto err_put;
	ret = exynos_gnss_request_irq(pdev, "watchdog", exynos_gnss_wdt_irq, NULL, g);
	if (ret < 0)
		goto err_put;
	ret = gnss_register_device(g->gdev);
	if (ret)
		goto err_put;
	return 0;

err_put:
	gnss_put_device(g->gdev);
	return ret;
}

static void exynos_gnss_remove(struct platform_device *pdev)
{
	struct exynos_gnss *g = platform_get_drvdata(pdev);

	gnss_deregister_device(g->gdev);
	exynos_gnss_power_off(g);	/* it must not write to memory given back */
	gnss_put_device(g->gdev);
}

static const struct of_device_id exynos_gnss_of_match[] = {
	{ .compatible = "samsung,exynos7870-gnss" },
	{ }
};
MODULE_DEVICE_TABLE(of, exynos_gnss_of_match);

static struct platform_driver exynos_gnss_driver = {
	.probe = exynos_gnss_probe,
	.remove = exynos_gnss_remove,
	.driver = {
		.name = "gnss-exynos7870",
		.of_match_table = exynos_gnss_of_match,
	},
};
module_platform_driver(exynos_gnss_driver);

MODULE_DESCRIPTION("Samsung Exynos 7870 GNSS receiver");
MODULE_LICENSE("GPL");
