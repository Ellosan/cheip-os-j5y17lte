// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) 2026 0xweird0
 * https://github.com/0xweird0/sm-t585-linux
 *
 * The SM-T585's driver (t585-modem.c, commit 7d8fe7f939a2) for the Galaxy J5
 * (2017), whose Exynos 7870 has the modem at the same addresses. Changed here:
 * the names, the board number the modem gets, and a check that its memory is
 * reserved in the device tree.
 */
#include <linux/arm-smccc.h>
#include <linux/completion.h>
#include <linux/crc32.h>
#include <linux/delay.h>
#include <linux/firmware.h>
#include <linux/if_arp.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/netdevice.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/of_irq.h>
#include <linux/platform_device.h>
#include <linux/poll.h>
#include <linux/skbuff.h>
#include <linux/unaligned.h>
#include <linux/wwan.h>

#define CP_MEM		0xb0000000
#define CP_MEM_SIZE	0x07400000
#define CP_LINK_BASE	0x40000000
#define CP_NV		0x04900000
#define CP_NV_SIZE	0x00100000
#define CP_MSG		0xb7400000
#define CP_MSG_SIZE	0x00400000
#define BOOT_INFO	0xaffff000

#define CALL_CP		0x82000700
#define CALL_CRYPTO_CLK	0x82001011
enum { CP_CHECK, CP_DUMP, CP_AGAIN, CP_READ, CP_WRITE };
#define CP_POWER	BIT(1)
#define CP_RESET	BIT(2)
#define CP_CLEAR_ACTIVE	BIT(6)
#define CP_CLEAR_RESET	BIT(8)
#define CP_GO		BIT(3)

#define PMU		0x10480000

#define MBOX		0x10500000
#define MBOX_SPI	0x171
#define FROM_CP_CLEAR	0x0c
#define FROM_CP_STATE	0x14
#define TO_CP_RAISE	0x1c
#define TO_CP_CLEAR	0x20
#define WORD(n)		(0x80 + 4 * (n))
enum {
	W_TO_CP = 0, W_FROM_CP = 1, W_AP_STATUS = 4, W_CP_STATUS = 5,
	W_AP_ACTIVE = 6, W_CP_ACTIVE = 9, W_INFO = 0x21,
};

#define MAGIC		0x00
#define ACCESS		0x04
#define MAGIC_START	0x424f4f54
#define MAGIC_READY	0xaa

#define MSG_CMD		0x40
#define MSG_ASK_FMT	0x20
#define MSG_ASK_RAW	0x10
#define MSG_READ_FMT	0x08
#define MSG_READ_RAW	0x04
#define MSG_FMT		0x02
#define MSG_RAW		0x01
#define MSG(x)		(0x80 | (x))
#define CMD(x)		MSG(MSG_CMD | (x))
#define CMD_INIT_END	CMD(2)
#define CMD_ASK_ACTIVE	CMD(3)
#define CMD_ACTIVE	CMD(4)
#define CMD_CRASH_RESET	CMD(7)
#define CMD_STARTED	CMD(8)
#define CMD_CRASH_EXIT	CMD(9)

#define FRAME		0xf8
#define FRAME_PADDED	0x04
#define FRAME_EXTRA	0x02
#define FRAME_PART	0x01
#define FRAME_HEAD	4

#define CH_BOOT		0xd7
#define CH_IPC		0xeb
#define CH_RFS		0xf5
#define CH_DATA		0x0a
#define CH_DATA_LAST	0x11

#define MAX_QUEUE	512
#define MAX_FRAME	2048
#define MAX_MBIM	4096

struct ring {
	u32 pos;
	u32 data;
	u32 size;
};

static const struct ring fmt_tx = { 0x08, 0x1000, 0x1000 };
static const struct ring fmt_rx = { 0x10, 0x2000, 0x1000 };
static const struct ring raw_tx = { 0x18, 0x3000, 0x1fd000 };
static const struct ring raw_rx = { 0x20, 0x200000, 0x200000 };

struct port {
	struct miscdevice misc;
	u8 channel;
	const struct ring *tx;
	u32 news;
	struct sk_buff_head queue;
	wait_queue_head_t wait;
	unsigned long open;
};

static struct platform_device *pdev;
static void __iomem *mbox, *msg;
static int irq;
static bool running, dead;
static u32 boot_answer;
static DECLARE_COMPLETION(started);
static DECLARE_COMPLETION(answered);
static DEFINE_SPINLOCK(tx_lock);
static struct net_device *data_dev;
static struct wwan_port *mbim;
static bool mbim_open;

static uint data_channel = CH_DATA;
module_param(data_channel, uint, 0644);
MODULE_PARM_DESC(data_channel, "Channel mobile data is sent on");
static DEFINE_SPINLOCK(tell_lock);

static int board = -1;
module_param(board, int, 0444);
MODULE_PARM_DESC(board, "Board revision, androidboot.revision from the bootloader");

static struct port ports[] = {
	{ .misc.name = "modem_ipc", .channel = CH_IPC, .tx = &fmt_tx, .news = MSG_FMT },
	{ .misc.name = "modem_rfs", .channel = CH_RFS, .tx = &raw_tx, .news = MSG_RAW },
	{ .misc.name = "modem_mbim" },
};
#define MBIM (&ports[2])

static unsigned long call(u32 fn, u32 a, u32 b, u32 c)
{
	struct arm_smccc_res r;

	arm_smccc_smc(fn, a, b, c, 0, 0, 0, 0, &r);
	return r.a0;
}

static int power(bool on)
{
	unsigned long v = call(CALL_CP, CP_READ, 0, 1);

	if (v & 0xffff)
		return -EIO;
	v >>= 16;
	if (call(CALL_CP, CP_WRITE, on ? v | CP_POWER : v & ~CP_POWER, 1))
		return -EIO;
	if (!on)
		return 0;

	v = call(CALL_CP, CP_READ, 0, 0);
	if (v & 0xffff)
		return -EIO;
	return call(CALL_CP, CP_WRITE, v >> 16 | CP_GO, 0) ? -EIO : 0;
}

static void set_power(u32 v)
{
	call(CALL_CP, CP_WRITE, v, 1);
	usleep_range(1000, 2000);
}

#define WAYS	3
static int again(int way)
{
	static const u16 sleep_regs[] = {
		0x0280, 0x1170, 0x11d0, 0x11d8, 0x11d4, 0x11cc
	};
	void __iomem *pmu = ioremap(PMU, 0x2000);
	u32 v;
	int i;

	if (!pmu)
		return -ENOMEM;
	for (i = 0; i < ARRAY_SIZE(sleep_regs); i++)
		writel(0, pmu + sleep_regs[i]);
	iounmap(pmu);

	v = call(CALL_CP, CP_READ, 0, 1) >> 16;
	set_power(v | CP_CLEAR_ACTIVE | CP_CLEAR_RESET);
	v &= ~(CP_POWER | CP_RESET | CP_CLEAR_ACTIVE | CP_CLEAR_RESET);
	switch (way) {
	case 0:
		set_power(v | CP_POWER);
		set_power(v | CP_POWER | CP_RESET);
		set_power(v | CP_POWER);
		break;
	case 1:
		set_power(v | CP_RESET);
		call(CALL_CP, CP_WRITE, 0, 0);
		msleep(50);
		set_power(v | CP_RESET | CP_POWER);
		set_power(v | CP_POWER);
		break;
	case 2:
		set_power(v);
		call(CALL_CP, CP_WRITE, 0, 0);
		msleep(50);
		break;
	}
	return call(CALL_CP, CP_AGAIN, 0, 0) ? -EBUSY : 0;
}

static void tell(u32 what)
{
	unsigned long flags;

	spin_lock_irqsave(&tell_lock, flags);
	writel(what, mbox + WORD(W_TO_CP));
	writel(BIT(0), mbox + TO_CP_RAISE);
	spin_unlock_irqrestore(&tell_lock, flags);
}

static void rings_empty(u32 magic)
{
	int i;

	writel(0, msg + ACCESS);
	for (i = 0x08; i < 0x28; i += 4)
		writel(0, msg + i);
	writel(magic, msg + MAGIC);
	wmb();
}

static void ring_put(const struct ring *r, u32 at, const u8 *from, u32 n)
{
	u32 part = min(n, r->size - at);

	memcpy_toio(msg + r->data + at, from, part);
	memcpy_toio(msg + r->data, from + part, n - part);
}

static void ring_get(const struct ring *r, u32 at, u8 *to, u32 n)
{
	u32 part = min(n, r->size - at);

	memcpy_fromio(to, msg + r->data + at, part);
	memcpy_fromio(to + part, msg + r->data, n - part);
}

static int send(const struct ring *r, u32 news, u8 channel, const void *data,
		u32 len)
{
	u8 head[FRAME_HEAD] = { FRAME | FRAME_PADDED, channel };
	u32 in, out, all = FRAME_HEAD + len, space;

	head[2] = all;
	head[3] = all >> 8;
	all = ALIGN(all, 8);

	spin_lock_bh(&tx_lock);
	in = readl(msg + r->pos);
	out = readl(msg + r->pos + 4);
	if (in >= r->size || out >= r->size) {
		spin_unlock_bh(&tx_lock);
		return -EIO;
	}
	space = (out + r->size - in - 1) % r->size;
	if (space < all) {
		spin_unlock_bh(&tx_lock);
		return -EAGAIN;
	}
	ring_put(r, in, head, FRAME_HEAD);
	ring_put(r, (in + FRAME_HEAD) % r->size, data, len);
	wmb();
	writel((in + all) % r->size, msg + r->pos);
	wmb();
	tell(MSG(news));
	spin_unlock_bh(&tx_lock);
	return 0;
}

static int data_open(struct net_device *dev)
{
	netif_start_queue(dev);
	return 0;
}

static int data_stop(struct net_device *dev)
{
	netif_stop_queue(dev);
	return 0;
}

static netdev_tx_t data_xmit(struct sk_buff *skb, struct net_device *dev)
{
	if (!running || dead || skb_linearize(skb) ||
	    send(&raw_tx, MSG_RAW, data_channel, skb->data, skb->len))
		dev_core_stats_tx_dropped_inc(dev);
	else
		dev_sw_netstats_tx_add(dev, 1, skb->len);
	dev_consume_skb_any(skb);
	return NETDEV_TX_OK;
}

static const struct net_device_ops data_ops = {
	.ndo_open = data_open,
	.ndo_stop = data_stop,
	.ndo_start_xmit = data_xmit,
};

static void data_setup(struct net_device *dev)
{
	dev->netdev_ops = &data_ops;
	dev->type = ARPHRD_RAWIP;
	dev->flags = IFF_POINTOPOINT | IFF_NOARP;
	dev->mtu = ETH_DATA_LEN;
	dev->min_mtu = 576;
	dev->max_mtu = ETH_DATA_LEN;
	dev->tx_queue_len = 1000;
	dev->pcpu_stat_type = NETDEV_PCPU_STAT_TSTATS;
	dev->needs_free_netdev = true;
}

static int data_newlink(void *unused, struct net_device *dev, u32 id,
			struct netlink_ext_ack *extack)
{
	int err;

	if (id || data_dev)
		return id ? -EINVAL : -EBUSY;
	err = register_netdevice(dev);
	if (!err)
		WRITE_ONCE(data_dev, dev);
	return err;
}

static void data_dellink(void *unused, struct net_device *dev, struct list_head *head)
{
	WRITE_ONCE(data_dev, NULL);
	unregister_netdevice_queue(dev, head);
}

static const struct wwan_ops data_wwan_ops = {
	.setup = data_setup,
	.newlink = data_newlink,
	.dellink = data_dellink,
};

static void data_receive(u8 channel, struct sk_buff *skb)
{
	u8 version = skb->len ? skb->data[0] >> 4 : 0;
	struct net_device *dev;

	if (channel != data_channel)
		dev_info_ratelimited(&pdev->dev, "data on channel %#x\n", channel);
	rcu_read_lock();
	dev = READ_ONCE(data_dev);
	if (!dev || !netif_running(dev) || (version != 4 && version != 6)) {
		rcu_read_unlock();
		kfree_skb(skb);
		return;
	}
	skb->dev = dev;
	skb->protocol = version == 4 ? htons(ETH_P_IP) : htons(ETH_P_IPV6);
	skb_reset_mac_header(skb);
	skb_reset_network_header(skb);
	dev_sw_netstats_rx_add(dev, skb->len);
	netif_rx(skb);
	rcu_read_unlock();
}

static int mbim_start(struct wwan_port *port)
{
	WRITE_ONCE(mbim_open, true);
	return 0;
}

static void mbim_stop(struct wwan_port *port)
{
	WRITE_ONCE(mbim_open, false);
	skb_queue_purge(&MBIM->queue);
}

static int mbim_tx(struct wwan_port *port, struct sk_buff *skb)
{
	if (dead)
		return -EIO;
	if (skb_queue_len(&MBIM->queue) >= MAX_QUEUE)
		return -EAGAIN;
	skb_queue_tail(&MBIM->queue, skb);
	wake_up_interruptible(&MBIM->wait);
	return 0;
}

static const struct wwan_port_ops mbim_ops = {
	.start = mbim_start,
	.stop = mbim_stop,
	.tx = mbim_tx,
};

static ssize_t mbim_write(const char __user *buf, size_t n)
{
	struct sk_buff *skb;

	if (!READ_ONCE(mbim_open))
		return -ENOTCONN;
	skb = alloc_skb(n, GFP_KERNEL);
	if (!skb)
		return -ENOMEM;
	if (copy_from_user(skb_put(skb, n), buf, n)) {
		kfree_skb(skb);
		return -EFAULT;
	}
	wwan_port_rx(mbim, skb);
	return n;
}

static void deliver(u8 channel, struct sk_buff *skb)
{
	int i;

	if (channel >= CH_DATA && channel <= CH_DATA_LAST) {
		data_receive(channel, skb);
		return;
	}

	if (channel == CH_BOOT && skb->len == 4) {
		boot_answer = get_unaligned_le32(skb->data);
		complete(&answered);
	}
	for (i = 0; i < ARRAY_SIZE(ports); i++) {
		struct port *p = &ports[i];

		if (!p->tx || p->channel != channel)
			continue;
		if (skb_queue_len(&p->queue) >= MAX_QUEUE) {
			dev_warn_ratelimited(&pdev->dev, "%s: nobody reads, message lost\n",
					     p->misc.name);
			break;
		}
		skb_queue_tail(&p->queue, skb);
		wake_up_interruptible(&p->wait);
		return;
	}
	kfree_skb(skb);
}

static void receive(const struct ring *r)
{
	u32 in = readl(msg + r->pos), out = readl(msg + r->pos + 4);
	u32 len, all, skip;
	struct sk_buff *skb;
	u8 head[FRAME_HEAD];

	if (in >= r->size || out >= r->size)
		return;
	rmb();

	while (in != out) {
		u32 there = (in + r->size - out) % r->size;

		if (there < FRAME_HEAD)
			break;
		ring_get(r, out, head, FRAME_HEAD);
		len = head[2] | head[3] << 8;
		all = head[0] & FRAME_PADDED ? ALIGN(len, 8) : len;
		skip = FRAME_HEAD;
		if (head[0] & FRAME_EXTRA)
			skip += head[0] & FRAME_PART ? 1 : 2;
		if ((head[0] & FRAME) != FRAME || len < skip || all > there) {
			dev_err_ratelimited(&pdev->dev, "bad frame %4ph, %u bytes dropped\n",
					    head, there);
			out = in;
			break;
		}
		skb = alloc_skb(len - skip, GFP_KERNEL);
		if (skb) {
			ring_get(r, (out + skip) % r->size,
				 skb_put(skb, len - skip), len - skip);
			deliver(head[1], skb);
		}
		out = (out + all) % r->size;
	}
	writel(out, msg + r->pos + 4);
}

static void died(const char *why)
{
	int i;

	dev_err(&pdev->dev, "modem stopped: %s\n", why);
	dead = true;
	for (i = 0; i < ARRAY_SIZE(ports); i++)
		wake_up_interruptible(&ports[i].wait);
}

static irqreturn_t modem_irq(int nr, void *unused)
{
	u32 what, bits = readl(mbox + FROM_CP_STATE) & 0xffff0000;

	if (!bits)
		return IRQ_NONE;
	writel(bits, mbox + FROM_CP_CLEAR);

	what = readl(mbox + WORD(W_FROM_CP)) & 0xffff;
	if (!running)
		dev_info(&pdev->dev, "interrupt %#x word %#x\n", bits, what);
	if (bits & BIT(16) && what & 0x80 && what & MSG_CMD) {
		switch (what) {
		case CMD_STARTED:
			if (readl(msg + MAGIC) != MAGIC_READY) {
				rings_empty(MAGIC_READY);
				writel(1, msg + ACCESS);
				wmb();
			}
			tell(CMD_INIT_END);
			running = true;
			complete(&started);
			break;
		case CMD_ASK_ACTIVE:
			tell(CMD_ACTIVE);
			break;
		case CMD_CRASH_RESET:
		case CMD_CRASH_EXIT:
			died("crash");
			break;
		default:
			dev_info(&pdev->dev, "command %#x\n", what);
		}
	}
	if (running && !dead && !readl(mbox + WORD(W_CP_ACTIVE)))
		died("no longer active");

	receive(&fmt_rx);
	receive(&raw_rx);
	if (bits & BIT(16) && what & 0x80 && !(what & MSG_CMD)) {
		if (what & MSG_ASK_FMT)
			tell(MSG(MSG_READ_FMT));
		if (what & MSG_ASK_RAW)
			tell(MSG(MSG_READ_RAW));
	}
	return IRQ_HANDLED;
}

static struct port *to_port(struct file *f)
{
	return container_of(f->private_data, struct port, misc);
}

static int port_open(struct inode *inode, struct file *f)
{
	return test_and_set_bit(0, &to_port(f)->open) ? -EBUSY : 0;
}

static int port_release(struct inode *inode, struct file *f)
{
	clear_bit(0, &to_port(f)->open);
	return 0;
}

static ssize_t port_read(struct file *f, char __user *buf, size_t n, loff_t *pos)
{
	struct port *p = to_port(f);
	struct sk_buff *skb;
	ssize_t ret;

	while (!(skb = skb_dequeue(&p->queue))) {
		if (dead)
			return 0;
		if (f->f_flags & O_NONBLOCK)
			return -EAGAIN;
		if (wait_event_interruptible(p->wait, dead || !skb_queue_empty(&p->queue)))
			return -ERESTARTSYS;
	}
	if (skb->len > n) {
		skb_queue_head(&p->queue, skb);
		return -EMSGSIZE;
	}
	ret = copy_to_user(buf, skb->data, skb->len) ? -EFAULT : skb->len;
	kfree_skb(skb);
	return ret;
}

static ssize_t port_write(struct file *f, const char __user *buf, size_t n, loff_t *pos)
{
	struct port *p = to_port(f);
	void *data;
	int err;

	if (!n || n > (p->tx ? MAX_FRAME : MAX_MBIM))
		return -EMSGSIZE;
	if (!running || dead)
		return -EIO;
	if (!p->tx)
		return mbim_write(buf, n);
	data = memdup_user(buf, n);
	if (IS_ERR(data))
		return PTR_ERR(data);
	err = send(p->tx, p->news, p->channel, data, n);
	kfree(data);
	return err ?: n;
}

static __poll_t port_poll(struct file *f, poll_table *t)
{
	struct port *p = to_port(f);

	poll_wait(f, &p->wait, t);
	return (skb_queue_empty(&p->queue) ? 0 : EPOLLIN | EPOLLRDNORM) |
	       (dead ? EPOLLHUP : EPOLLOUT | EPOLLWRNORM);
}

static const struct file_operations port_fops = {
	.owner = THIS_MODULE,
	.open = port_open,
	.release = port_release,
	.read = port_read,
	.write = port_write,
	.poll = port_poll,
};

struct part {
	char name[12];
	__le32 from, to, size, crc, id;
};

static int load(void)
{
	const struct firmware *fw, *nv;
	const struct part *t;
	void __iomem *mem;
	u32 size[2];
	int i, err;

	err = request_firmware(&fw, "j5-modem.bin", &pdev->dev);
	if (err)
		return err;
	err = request_firmware(&nv, "j5-modem-nv.bin", &pdev->dev);
	if (err)
		goto out_fw;
	err = -EINVAL;
	if (nv->size != CP_NV_SIZE || fw->size < 3 * sizeof(*t))
		goto out;
	err = -ENOMEM;
	mem = ioremap_wc(CP_MEM, CP_MEM_SIZE);
	if (!mem)
		goto out;

	err = -EINVAL;
	t = (const void *)fw->data;
	for (i = 1; i <= 2; i++) {
		u32 from = le32_to_cpu(t[i].from), n = le32_to_cpu(t[i].size);
		u32 to = le32_to_cpu(t[i].to) - CP_LINK_BASE;

		if (strncmp(t[i].name, i == 1 ? "BOOT" : "MAIN", 12) ||
		    from > fw->size || n > fw->size - from ||
		    to > CP_MEM_SIZE || n > CP_MEM_SIZE - to ||
		    (crc32(~0, fw->data + from, n) ^ ~0) != le32_to_cpu(t[i].crc)) {
			dev_err(&pdev->dev, "modem software is damaged\n");
			goto unmap;
		}
		memcpy_toio(mem + to, fw->data + from, n);
		size[i - 1] = n;
	}
	memcpy_toio(mem + CP_NV, nv->data, nv->size);
	wmb();

	call(CALL_CRYPTO_CLK, 0, 0, 0);
	err = call(CALL_CP, CP_CHECK, size[0], size[1]) ? -EACCES : 0;
	call(CALL_CRYPTO_CLK, 1, 0, 0);
	if (err)
		dev_err(&pdev->dev, "secure firmware refuses the modem software\n");
unmap:
	iounmap(mem);
out:
	release_firmware(nv);
out_fw:
	release_firmware(fw);
	return err;
}

static uint ds;
module_param(ds, uint, 0444);
static uint wait_ms;
module_param(wait_ms, uint, 0444);

static void dump(const char *when)
{
	dev_info(&pdev->dev, "%s: from-state %#x to-state %#x/%#x cp_status %#x cp_active %#x word1 %#x word0 %#x info %#x\n",
		 when, readl(mbox + FROM_CP_STATE), readl(mbox + 0x24), readl(mbox + 0x28),
		 readl(mbox + WORD(W_CP_STATUS)), readl(mbox + WORD(W_CP_ACTIVE)),
		 readl(mbox + WORD(W_FROM_CP)), readl(mbox + WORD(W_TO_CP)), readl(mbox + WORD(W_INFO)));
	dev_info(&pdev->dev, "%s: msg %*ph\n", when, 0, "");
	print_hex_dump(KERN_INFO, "  head ", DUMP_PREFIX_OFFSET, 16, 4, (__force void *)msg, 0x40, false);
	print_hex_dump(KERN_INFO, "  rawtx ", DUMP_PREFIX_OFFSET, 16, 4, (__force void *)msg + 0x3000, 0x20, false);
	print_hex_dump(KERN_INFO, "  rawrx ", DUMP_PREFIX_OFFSET, 16, 4, (__force void *)msg + 0x200000, 0x20, false);
	print_hex_dump(KERN_INFO, "  mbox ", DUMP_PREFIX_OFFSET, 16, 4, (__force void *)mbox, 0x180, false);
	dev_info(&pdev->dev, "%s: ctrl ns %#lx s %#lx\n", when, call(CALL_CP, CP_READ, 0, 1), call(CALL_CP, CP_READ, 0, 0));
}

static int boot_word(u32 word, u32 answer)
{
	__le32 w = cpu_to_le32(word);
	int err;

	reinit_completion(&answered);
	err = send(&raw_tx, MSG_RAW, CH_BOOT, &w, sizeof(w));
	if (err)
		return err;
	if (!wait_for_completion_timeout(&answered, 3 * HZ)) {
		dev_info(&pdev->dev, "no answer to %#x\n", word);
		dump("timeout");
		return -ETIMEDOUT;
	}
	dev_info(&pdev->dev, "%#x answered %#x\n", word, boot_answer);
	return boot_answer == answer ? 0 : -EPROTO;
}

static int wake(void)
{
	void __iomem *info = ioremap_wc(BOOT_INFO, 0x1000);
	int i, err;

	if (!info)
		return -ENOMEM;
	for (i = 0; i < 64; i++)
		writel(0, mbox + WORD(i));
	writel(0xffff0000, mbox + FROM_CP_CLEAR);
	writel(0xffff, mbox + TO_CP_CLEAR);
	/* bit 8 would announce a second SIM: only the first is used */
	writel(board | (ds & 1) << 8, mbox + WORD(W_INFO));
	memset_io(msg, 0, 0x3000);
	writel(MAGIC_START, msg + MAGIC);
	for (i = 0; i < 0x800; i += 4)
		writel(readl(info + i), msg + 0x1000 + i);
	iounmap(info);
	writel(1, mbox + WORD(W_AP_ACTIVE));
	wmb();

	err = power(true);
	dev_info(&pdev->dev, "power on: %d\n", err);
	if (err)
		return err;
	for (i = 0; i < 50; i++) {
		if (readl(mbox + WORD(W_CP_STATUS)))
			return 0;
		msleep(20);
	}
	power(false);
	return -ETIMEDOUT;
}

static int start(void)
{
	int err;

	dump("awake");
	msleep(wait_ms);
	rings_empty(MAGIC_START);
	writel(1, mbox + WORD(W_AP_STATUS));

	err = boot_word(0x900d, 0xa00d);
	if (!err)
		err = boot_word(0x9f00, 0xaf00);
	if (!err && !wait_for_completion_timeout(&started, 15 * HZ))
		err = -ETIMEDOUT;
	return err;
}

static int map_irq(void)
{
	struct of_phandle_args a = {
		.args_count = 3,
		.args = { 0, MBOX_SPI, IRQ_TYPE_LEVEL_HIGH },
	};
	int nr;

	a.np = of_find_compatible_node(NULL, NULL, "arm,cortex-a15-gic");
	if (!a.np)
		return -ENODEV;
	nr = irq_create_of_mapping(&a);
	of_node_put(a.np);
	return nr ?: -EINVAL;
}

static int modem_probe(struct platform_device *device)
{
	int i, err, way;
	bool before;

	pdev = device;
	for (i = 0; i < ARRAY_SIZE(ports); i++) {
		skb_queue_head_init(&ports[i].queue);
		init_waitqueue_head(&ports[i].wait);
		ports[i].misc.minor = MISC_DYNAMIC_MINOR;
		ports[i].misc.fops = &port_fops;
		ports[i].misc.mode = 0600;
	}

	err = -ENOMEM;
	mbox = ioremap(MBOX, 0x180);
	msg = ioremap_wc(CP_MSG, CP_MSG_SIZE);
	if (!mbox || !msg)
		goto fail;
	irq = map_irq();
	err = irq;
	if (irq < 0)
		goto fail;

	before = !(call(CALL_CP, CP_READ, 0, 1) & 0xffff);
	for (way = 0; way < (before ? WAYS : 1); way++) {
		err = before ? again(way) : 0;
		if (!err)
			err = load();
		if (err)
			goto fail;
		err = wake();
		if (before)
			dev_info(&pdev->dev, "another start, way %d: %d\n", way, err);
		if (!err)
			break;
	}
	if (err) {
		dev_err(&pdev->dev, "it does not start, restart the phone\n");
		goto fail;
	}
	err = request_threaded_irq(irq, NULL, modem_irq, IRQF_ONESHOT | IRQF_NO_SUSPEND,
				   "j5y17-modem", &pdev->dev);
	if (err)
		goto fail;
	err = start();
	if (err) {
		dev_err(&pdev->dev, "start failed: %d\n", err);
		goto off;
	}
	err = wwan_register_ops(&pdev->dev, &data_wwan_ops, NULL, 0);
	if (err)
		goto off;
	mbim = wwan_create_port(&pdev->dev, WWAN_PORT_MBIM, &mbim_ops, NULL, NULL);
	if (IS_ERR(mbim)) {
		err = PTR_ERR(mbim);
		goto no_port;
	}
	for (i = 0; i < ARRAY_SIZE(ports); i++) {
		err = misc_register(&ports[i].misc);
		if (err)
			goto unregister;
	}
	dev_info(&pdev->dev, "modem runs\n");
	return 0;

unregister:
	while (i--)
		misc_deregister(&ports[i].misc);
	wwan_remove_port(mbim);
no_port:
	wwan_unregister_ops(&pdev->dev);
off:
	power(false);
	free_irq(irq, &pdev->dev);
	for (i = 0; i < ARRAY_SIZE(ports); i++)
		skb_queue_purge(&ports[i].queue);
fail:
	if (msg)
		iounmap(msg);
	if (mbox)
		iounmap(mbox);
	return err;
}

static void modem_remove(struct platform_device *device)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(ports); i++)
		misc_deregister(&ports[i].misc);
	wwan_remove_port(mbim);
	wwan_unregister_ops(&pdev->dev);
	writel(0, mbox + WORD(W_AP_ACTIVE));
	power(false);
	free_irq(irq, &pdev->dev);
	for (i = 0; i < ARRAY_SIZE(ports); i++)
		skb_queue_purge(&ports[i].queue);
	iounmap(msg);
	iounmap(mbox);
}

static struct platform_driver modem_driver = {
	.driver.name = "j5y17-modem",
	.remove = modem_remove,
};
static struct platform_device *modem;

/* Linux must not use the memory the modem writes to */
static bool __init reserved(const char *compatible, u32 start, u32 size)
{
	struct device_node *np = of_find_compatible_node(NULL, NULL, compatible);
	struct resource r;
	bool ok;

	ok = np && of_property_read_bool(np, "no-map") &&
	     !of_address_to_resource(np, 0, &r) &&
	     r.start == start && resource_size(&r) == size;
	of_node_put(np);
	return ok;
}

static int __init modem_init(void)
{
	if (!of_machine_is_compatible("samsung,j5y17lte") ||
	    !reserved("samsung,exynos7870-modem-shmem", CP_MEM, CP_MEM_SIZE + CP_MSG_SIZE) ||
	    !reserved("samsung,exynos7870-deliver-cp", BOOT_INFO, 0x1000))
		return -ENODEV;
	if (board < 0 || board > 255) {
		pr_err("j5y17-modem: board= is missing\n");
		return -EINVAL;
	}
	modem = platform_create_bundle(&modem_driver, modem_probe, NULL, 0, NULL, 0);
	return PTR_ERR_OR_ZERO(modem);
}
module_init(modem_init);

static void __exit modem_exit(void)
{
	platform_device_unregister(modem);
	platform_driver_unregister(&modem_driver);
}
module_exit(modem_exit);

MODULE_DESCRIPTION("Modem of the Galaxy J5 (2017)");
MODULE_FIRMWARE("j5-modem.bin");
MODULE_FIRMWARE("j5-modem-nv.bin");
MODULE_LICENSE("GPL");
