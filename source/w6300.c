// SPDX-License-Identifier: GPL-2.0-only
/* W6300 MACRAW netdev, inspired by seok930927/W5500_Driver batch RX.
 * TCP/IP runs in Linux. All SPI operations run in sleepable work context.
 */
#include <linux/atomic.h>
#include <linux/delay.h>
#include <linux/etherdevice.h>
#include <linux/ethtool.h>
#include <linux/gpio/consumer.h>
#include <linux/interrupt.h>
#include <linux/jiffies.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/property.h>
#include <linux/spi/spi.h>
#include <linux/workqueue.h>

#include "w6300_proto.h"
#include "w6300_regs.h"

#define W6300_RX_CAP (W6300_BUFFER_SIZE + W6300_FRAME_MAX + 2)
#define W6300_RX_BATCHES 4

struct w6300_priv {
	struct spi_device *spi;
	struct net_device *ndev;
	struct gpio_desc *reset;
	struct mutex lock; /* hardware state, open/stop and the service worker */
	struct delayed_work service;
	struct sk_buff_head tx_queue;
	atomic_t irq_masked;
	atomic_t restart;
	bool running;
	bool quad;
	bool tx_inflight;
	u16 rx_rd;
	u16 tx_wr;
	unsigned int partial;
	unsigned int tx_len;
	unsigned long tx_deadline;
	unsigned long next_link;
	size_t max_chunk;
	u8 *header; /* kmalloc buffers: never map a stack object for DMA */
	u8 *reg;
	u8 *rx;
};

static int w6300_transfer(struct w6300_priv *p, u8 block, u16 addr,
			  void *buf, size_t len, bool write)
{
	struct spi_transfer x[3] = { };

	if (!len || len > p->max_chunk)
		return -EMSGSIZE;
	w6300_header(p->header, block, addr, write, p->quad);
	if (p->quad) {
		/* RP1 enhanced-message adapter: 8-bit single instruction followed
		 * by 24 quad bits = 16 address bits + 8 dummy bits. Using a 3-byte
		 * address phase preserves the required TWO TX dummy clocks too;
		 * this adapter cannot use WAIT_CYCLES for quad writes.
		 */
		x[0].tx_buf = p->header;
		x[0].len = 1;
		x[0].tx_nbits = SPI_NBITS_SINGLE;
		x[1].tx_buf = p->header + 1;
		x[1].len = 3;
		x[1].tx_nbits = SPI_NBITS_QUAD;
		x[2].len = len;
		x[2].tx_buf = write ? buf : NULL;
		x[2].rx_buf = write ? NULL : buf;
		x[2].tx_nbits = write ? SPI_NBITS_QUAD : 0;
		x[2].rx_nbits = write ? 0 : SPI_NBITS_QUAD;
		return spi_sync_transfer(p->spi, x, ARRAY_SIZE(x));
	}
	x[0].tx_buf = p->header;
	x[0].len = 4;
	x[1].len = len;
	x[1].tx_buf = write ? buf : NULL;
	x[1].rx_buf = write ? NULL : buf;
	return spi_sync_transfer(p->spi, x, 2);
}

static int w6300_read8(struct w6300_priv *p, u8 block, u16 addr)
{
	int ret = w6300_transfer(p, block, addr, p->reg, 1, false);

	return ret ? ret : p->reg[0];
}

static int w6300_write8(struct w6300_priv *p, u8 block, u16 addr, u8 value)
{
	p->reg[0] = value;
	return w6300_transfer(p, block, addr, p->reg, 1, true);
}

static int w6300_read16(struct w6300_priv *p, u8 block, u16 addr)
{
	int ret = w6300_transfer(p, block, addr, p->reg, 2, false);

	return ret ? ret : ((unsigned int)p->reg[0] << 8) | p->reg[1];
}

static int w6300_write16(struct w6300_priv *p, u8 block, u16 addr, u16 value)
{
	p->reg[0] = value >> 8;
	p->reg[1] = value;
	return w6300_transfer(p, block, addr, p->reg, 2, true);
}

static int w6300_stable16(struct w6300_priv *p, u16 addr)
{
	int prev, value, i;

	prev = w6300_read16(p, W6300_SOCKET(0), addr);
	if (prev < 0)
		return prev;
	for (i = 0; i < 8; i++) {
		value = w6300_read16(p, W6300_SOCKET(0), addr);
		if (value < 0 || value == prev)
			return value;
		prev = value;
	}
	return -EAGAIN;
}

static int w6300_command(struct w6300_priv *p, u8 command)
{
	unsigned long deadline = jiffies + msecs_to_jiffies(100);
	int ret;

	ret = w6300_write8(p, W6300_SOCKET(0), W6300_SN_CR, command);
	if (ret)
		return ret;
	do {
		ret = w6300_read8(p, W6300_SOCKET(0), W6300_SN_CR);
		if (ret <= 0)
			return ret;
		usleep_range(20, 40);
	} while (time_before(jiffies, deadline));
	return -ETIMEDOUT;
}

static int w6300_ring_io(struct w6300_priv *p, u8 block, u16 ptr,
			  u8 *data, unsigned int len, bool write)
{
	unsigned int n;
	int ret;

	while (len) {
		n = min_t(size_t, w6300_ring_chunk(ptr, len), p->max_chunk);
		ret = w6300_transfer(p, block, ptr & (W6300_BUFFER_SIZE - 1),
				      data, n, write);
		if (ret)
			return ret;
		ptr += n;
		data += n;
		len -= n;
	}
	return 0;
}

static int w6300_hw_start(struct w6300_priv *p)
{
	int ret, i;

	ret = w6300_write8(p, W6300_COMMON, W6300_CHPLCKR, 0xce);
	if (ret)
		return ret;
	ret = w6300_write8(p, W6300_COMMON, W6300_SYCR0, 0);
	if (ret)
		return ret;
	msleep(10);
	ret = w6300_write8(p, W6300_COMMON, W6300_SIMR, 0);
	if (ret)
		return ret;
	ret = w6300_write8(p, W6300_COMMON, W6300_NETLCKR, 0x3a);
	if (ret)
		return ret;
	memcpy(p->reg, p->ndev->dev_addr, ETH_ALEN);
	ret = w6300_transfer(p, W6300_COMMON, W6300_SHAR,
			      p->reg, ETH_ALEN, true);
	if (ret)
		return ret;
	/* Free other sockets BEFORE assigning the full 32 KiB to socket 0. */
	for (i = 7; i >= 0; i--) {
		ret = w6300_write8(p, W6300_SOCKET(i), W6300_SN_RX_BSR,
				    i ? 0 : 32);
		if (ret)
			return ret;
		ret = w6300_write8(p, W6300_SOCKET(i), W6300_SN_TX_BSR,
				    i ? 0 : 32);
		if (ret)
			return ret;
	}
	/* Receive all MAC frames and let Linux apply multicast/unicast
	 * filtering. This also supports promiscuous/allmulti without closing
	 * socket 0 when the address list changes.
	 */
	ret = w6300_write8(p, W6300_SOCKET(0), W6300_SN_MR, W6300_MACRAW);
	if (ret)
		return ret;
	ret = w6300_write8(p, W6300_SOCKET(0), W6300_SN_IRCLR, 0x1f);
	if (ret)
		return ret;
	ret = w6300_command(p, W6300_CMD_OPEN);
	if (ret)
		return ret;
	ret = w6300_read8(p, W6300_SOCKET(0), W6300_SN_SR);
	if (ret < 0)
		return ret;
	if (ret != W6300_SOCK_MACRAW)
		return -EIO;
	ret = w6300_read16(p, W6300_SOCKET(0), W6300_SN_RX_RD);
	if (ret < 0)
		return ret;
	p->rx_rd = ret;
	ret = w6300_read16(p, W6300_SOCKET(0), W6300_SN_TX_WR);
	if (ret < 0)
		return ret;
	p->tx_wr = ret;
	p->partial = 0;
	p->tx_inflight = false;
	p->next_link = jiffies;
	ret = w6300_write8(p, W6300_SOCKET(0), W6300_SN_IMR,
			    W6300_IR_SENDOK | W6300_IR_TIMEOUT | W6300_IR_RECV);
	if (ret)
		return ret;
	ret = w6300_write8(p, W6300_COMMON, W6300_CHPLCKR, 0xce);
	if (ret)
		return ret;
	ret = w6300_write8(p, W6300_COMMON, W6300_SYCR1, 0x80);
	if (ret)
		return ret;
	return w6300_write8(p, W6300_COMMON, W6300_SIMR, 1);
}

static void w6300_hw_stop(struct w6300_priv *p)
{
	w6300_write8(p, W6300_COMMON, W6300_SIMR, 0);
	w6300_command(p, W6300_CMD_CLOSE);
}

static int w6300_rx_batch(struct w6300_priv *p)
{
	struct net_device *ndev = p->ndev;
	unsigned int pos = 0;
	int len, total, ret;

	len = w6300_stable16(p, W6300_SN_RX_RSR);
	if (len <= 0)
		return len;
	if (len > W6300_BUFFER_SIZE || p->partial + len > W6300_RX_CAP)
		return -EPROTO;
	ret = w6300_ring_io(p, W6300_RX, p->rx_rd,
			     p->rx + p->partial, len, false);
	if (ret)
		return ret;
	/* Return hardware space once per collected chunk, not per frame. */
	p->rx_rd += len;
	ret = w6300_write16(p, W6300_SOCKET(0), W6300_SN_RX_RD, p->rx_rd);
	if (ret)
		return ret;
	ret = w6300_command(p, W6300_CMD_RECV);
	if (ret)
		return ret;
	p->partial += len;
	while ((total = w6300_frame_size(p->rx + pos, p->partial - pos)) > 0) {
		struct sk_buff *skb;
		unsigned int payload = total - 2;

		skb = netdev_alloc_skb_ip_align(ndev, payload);
		if (skb) {
			skb_put_data(skb, p->rx + pos + 2, payload);
			skb->protocol = eth_type_trans(skb, ndev);
			ndev->stats.rx_packets++;
			ndev->stats.rx_bytes += payload;
			netif_rx(skb);
		} else {
			ndev->stats.rx_dropped++;
		}
		pos += total;
	}
	if (total < 0) {
		ndev->stats.rx_length_errors++;
		return -EPROTO;
	}
	p->partial -= pos;
	if (p->partial && pos)
		memmove(p->rx, p->rx + pos, p->partial);
	return len;
}

static int w6300_tx_one(struct w6300_priv *p)
{
	struct sk_buff *skb;
	int ret, free;

	if (p->tx_inflight || skb_queue_empty(&p->tx_queue))
		return 0;
	free = w6300_stable16(p, W6300_SN_TX_FSR);
	if (free < 0)
		return free;
	skb = skb_peek(&p->tx_queue);
	if (!skb || free < skb->len)
		return -ENOSPC;
	skb = skb_dequeue(&p->tx_queue);
	ret = w6300_ring_io(p, W6300_TX, p->tx_wr, skb->data, skb->len, true);
	if (!ret)
		ret = w6300_write16(p, W6300_SOCKET(0), W6300_SN_TX_WR,
				     p->tx_wr + skb->len);
	if (!ret)
		ret = w6300_command(p, W6300_CMD_SEND);
	if (!ret) {
		p->tx_wr += skb->len;
		p->tx_len = skb->len;
		p->tx_inflight = true;
		p->tx_deadline = jiffies + msecs_to_jiffies(1000);
		netif_trans_update(p->ndev);
	} else {
		p->ndev->stats.tx_errors++;
		p->ndev->stats.tx_dropped++;
	}
	dev_kfree_skb_any(skb);
	return ret;
}

static void w6300_mask_irq(struct w6300_priv *p)
{
	if (atomic_cmpxchg(&p->irq_masked, 0, 1) == 0)
		disable_irq_nosync(p->spi->irq);
}

static irqreturn_t w6300_irq(int irq, void *arg)
{
	struct w6300_priv *p = arg;

	w6300_mask_irq(p);
	mod_delayed_work(system_wq, &p->service, 0);
	return IRQ_HANDLED;
}

static void w6300_service(struct work_struct *work)
{
	struct w6300_priv *p = container_of(to_delayed_work(work),
						struct w6300_priv, service);
	unsigned long delay = msecs_to_jiffies(1000);
	int ret = 0, ir, n, phy;
	bool more = false;

	mutex_lock(&p->lock);
	if (!p->running)
		goto out;
	if (atomic_xchg(&p->restart, 0)) {
		ret = -ETIMEDOUT;
		goto recover;
	}
	for (n = 0; n < W6300_RX_BATCHES; n++) {
		ir = w6300_read8(p, W6300_SOCKET(0), W6300_SN_IR);
		if (ir < 0) {
			ret = ir;
			goto recover;
		}
		if (ir) {
			ret = w6300_write8(p, W6300_SOCKET(0), W6300_SN_IRCLR, ir);
			if (ret)
				goto recover;
		}
		if (p->tx_inflight && (ir & W6300_IR_SENDOK)) {
			p->ndev->stats.tx_packets++;
			p->ndev->stats.tx_bytes += p->tx_len;
			p->tx_inflight = false;
			netif_wake_queue(p->ndev);
		} else if ((ir & W6300_IR_TIMEOUT) ||
			   (p->tx_inflight && time_after_eq(jiffies, p->tx_deadline))) {
			ret = -ETIMEDOUT;
			goto recover;
		}
		ret = w6300_tx_one(p);
		if (ret && ret != -EAGAIN)
			goto recover;
		ret = w6300_rx_batch(p);
		if (ret < 0 && ret != -EAGAIN)
			goto recover;
		more = ret != 0;
		if (!more)
			break;
	}
	if (time_after_eq(jiffies, p->next_link)) {
		phy = w6300_read8(p, W6300_COMMON, W6300_PHYSR);
		if (phy < 0) {
			ret = phy;
			goto recover;
		}
		if (phy & W6300_LINK_UP)
			netif_carrier_on(p->ndev);
		else
			netif_carrier_off(p->ndev);
		p->next_link = jiffies + msecs_to_jiffies(1000);
	}
	if (more) {
		/* Bound each worker invocation; allow TX/stop to make progress. */
		w6300_mask_irq(p);
		delay = 0;
	} else {
		if (atomic_cmpxchg(&p->irq_masked, 1, 0) == 1)
			enable_irq(p->spi->irq);
		if (p->tx_inflight || !skb_queue_empty(&p->tx_queue))
			delay = msecs_to_jiffies(10);
	}
	goto schedule;

recover:
	w6300_mask_irq(p);
	netif_carrier_off(p->ndev);
	if (p->tx_inflight) {
		p->ndev->stats.tx_errors++;
		p->ndev->stats.tx_dropped++;
		p->tx_inflight = false;
	}
	dev_err_ratelimited(&p->spi->dev, "I/O or framing error %d; resetting\n", ret);
	ret = w6300_hw_start(p);
	if (ret) {
		netif_stop_queue(p->ndev);
		/* Stay IRQ-masked if the bus is dead, and retry with backoff. */
		atomic_set(&p->restart, 1);
		delay = msecs_to_jiffies(1000);
	} else {
		netif_wake_queue(p->ndev);
		if (atomic_cmpxchg(&p->irq_masked, 1, 0) == 1)
			enable_irq(p->spi->irq);
		delay = 0;
	}
schedule:
	/* queue_delayed_work does not postpone an immediate IRQ/TX kick that
	 * arrived while this worker was running (mod_delayed_work would).
	 */
	queue_delayed_work(system_wq, &p->service, delay);
out:
	mutex_unlock(&p->lock);
}

static netdev_tx_t w6300_start_xmit(struct sk_buff *skb, struct net_device *ndev)
{
	struct w6300_priv *p = netdev_priv(ndev);

	/* No SG/checksum offload is advertised. Padding also makes short ARP
	 * frames deterministic rather than exposing stale TX buffer contents.
	 */
	if (skb->len > W6300_FRAME_MAX || skb_linearize(skb)) {
		ndev->stats.tx_dropped++;
		dev_kfree_skb_any(skb);
		return NETDEV_TX_OK;
	}
	if (skb_put_padto(skb, ETH_ZLEN)) {
		ndev->stats.tx_dropped++;
		return NETDEV_TX_OK;
	}
	netif_stop_queue(ndev);
	skb_queue_tail(&p->tx_queue, skb);
	mod_delayed_work(system_wq, &p->service, 0);
	return NETDEV_TX_OK;
}

static void w6300_tx_timeout(struct net_device *ndev, unsigned int queue)
{
	struct w6300_priv *p = netdev_priv(ndev);

	atomic_set(&p->restart, 1);
	mod_delayed_work(system_wq, &p->service, 0);
}

static int w6300_open(struct net_device *ndev)
{
	struct w6300_priv *p = netdev_priv(ndev);
	int ret;

	mutex_lock(&p->lock);
	ret = w6300_hw_start(p);
	if (!ret) {
		atomic_set(&p->restart, 0);
		p->running = true;
		netif_carrier_off(ndev);
		netif_start_queue(ndev);
		if (atomic_cmpxchg(&p->irq_masked, 1, 0) == 1)
			enable_irq(p->spi->irq);
		mod_delayed_work(system_wq, &p->service, 0);
	} else {
		w6300_hw_stop(p);
	}
	mutex_unlock(&p->lock);
	return ret;
}

static int w6300_stop(struct net_device *ndev)
{
	struct w6300_priv *p = netdev_priv(ndev);

	netif_tx_disable(ndev);
	mutex_lock(&p->lock);
	p->running = false;
	w6300_mask_irq(p);
	mutex_unlock(&p->lock);
	synchronize_irq(p->spi->irq);
	cancel_delayed_work_sync(&p->service);
	mutex_lock(&p->lock);
	w6300_hw_stop(p);
	p->tx_inflight = false;
	p->partial = 0;
	skb_queue_purge(&p->tx_queue);
	netif_carrier_off(ndev);
	mutex_unlock(&p->lock);
	return 0;
}

static const struct net_device_ops w6300_netdev_ops = {
	.ndo_open = w6300_open,
	.ndo_stop = w6300_stop,
	.ndo_start_xmit = w6300_start_xmit,
	.ndo_tx_timeout = w6300_tx_timeout,
	.ndo_set_mac_address = eth_mac_addr, /* changes only while down */
	.ndo_validate_addr = eth_validate_addr,
};

static void w6300_get_drvinfo(struct net_device *ndev, struct ethtool_drvinfo *info)
{
	strscpy(info->driver, "w6300", sizeof(info->driver));
	strscpy(info->bus_info, dev_name(ndev->dev.parent), sizeof(info->bus_info));
}

static const struct ethtool_ops w6300_ethtool_ops = {
	.get_drvinfo = w6300_get_drvinfo,
	.get_link = ethtool_op_get_link,
};

static int w6300_probe(struct spi_device *spi)
{
	struct net_device *ndev;
	struct w6300_priv *p;
	u32 tx_width = 1, rx_width = 1;
	u8 mac[ETH_ALEN];
	int ret, major, minor;
	size_t message_max;

	if (spi->irq <= 0)
		return dev_err_probe(&spi->dev, -EINVAL, "INTn interrupt is required\n");
	ndev = alloc_etherdev(sizeof(*p));
	if (!ndev)
		return -ENOMEM;
	p = netdev_priv(ndev);
	p->spi = spi;
	p->ndev = ndev;
	mutex_init(&p->lock);
	skb_queue_head_init(&p->tx_queue);
	INIT_DELAYED_WORK(&p->service, w6300_service);
	atomic_set(&p->irq_masked, 1); /* request_irq uses IRQF_NO_AUTOEN */
	atomic_set(&p->restart, 0);
	SET_NETDEV_DEV(ndev, &spi->dev);
	spi_set_drvdata(spi, ndev);
	device_property_read_u32(&spi->dev, "spi-tx-bus-width", &tx_width);
	device_property_read_u32(&spi->dev, "spi-rx-bus-width", &rx_width);
	if ((tx_width != 1 && tx_width != 4) || rx_width != tx_width) {
		ret = -EINVAL;
		goto free_netdev;
	}
	p->quad = tx_width == 4;
	if (p->quad && (spi->controller->mode_bits & (SPI_TX_QUAD | SPI_RX_QUAD)) !=
			(SPI_TX_QUAD | SPI_RX_QUAD)) {
		ret = dev_err_probe(&spi->dev, -EOPNOTSUPP,
				    "controller needs both TX-quad and RX-quad support\n");
		goto free_netdev;
	}
	spi->bits_per_word = 8;
	if (p->quad)
		spi->mode |= SPI_TX_QUAD | SPI_RX_QUAD;
	if ((spi->mode & (SPI_CPOL | SPI_CPHA)) != SPI_MODE_0 &&
	    (spi->mode & (SPI_CPOL | SPI_CPHA)) != SPI_MODE_3) {
		ret = -EINVAL;
		goto free_netdev;
	}
	ret = spi_setup(spi);
	if (ret)
		goto free_netdev;
	message_max = spi_max_message_size(spi);
	if (message_max <= 4 || spi_max_transfer_size(spi) < ETH_ALEN) {
		ret = -EMSGSIZE;
		goto free_netdev;
	}
	p->max_chunk = min_t(size_t, W6300_BUFFER_SIZE,
			min(spi_max_transfer_size(spi), message_max - 4));
	if (p->max_chunk < ETH_ALEN) {
		ret = -EMSGSIZE;
		goto free_netdev;
	}
	p->header = devm_kmalloc(&spi->dev, 4, GFP_KERNEL);
	p->reg = devm_kmalloc(&spi->dev, ETH_ALEN, GFP_KERNEL);
	p->rx = devm_kmalloc(&spi->dev, W6300_RX_CAP, GFP_KERNEL);
	if (!p->header || !p->reg || !p->rx) {
		ret = -ENOMEM;
		goto free_netdev;
	}
	p->reset = devm_gpiod_get_optional(&spi->dev, "reset", GPIOD_OUT_HIGH);
	if (IS_ERR(p->reset)) {
		ret = PTR_ERR(p->reset);
		goto free_netdev;
	}
	if (p->reset) {
		msleep(2);
		gpiod_set_value_cansleep(p->reset, 0);
		msleep(100);
	}
	major = w6300_read16(p, W6300_COMMON, W6300_CIDR);
	minor = w6300_read8(p, W6300_COMMON, W6300_CIDR2);
	if (major < 0 || minor < 0) {
		ret = major < 0 ? major : minor;
		goto free_netdev;
	}
	/* W6300's major CIDR is 0x6100; minor CIDR2 distinguishes W6300. */
	if (major != 0x6100 || minor != 0x11) {
		ret = dev_err_probe(&spi->dev, -ENODEV,
				    "unexpected chip ID %04x:%02x (expected 6100:11)\n",
				    major, minor);
		goto free_netdev;
	}
	ret = w6300_write8(p, W6300_COMMON, W6300_SIMR, 0);
	if (ret)
		goto free_netdev;
	ndev->netdev_ops = &w6300_netdev_ops;
	ndev->ethtool_ops = &w6300_ethtool_ops;
	ndev->watchdog_timeo = msecs_to_jiffies(2000);
	ndev->min_mtu = ETH_MIN_MTU;
	ndev->max_mtu = ETH_DATA_LEN;
	ndev->features |= NETIF_F_VLAN_CHALLENGED;
	if (!device_get_ethdev_address(&spi->dev, ndev)) {
		/* MAC supplied by firmware/device tree. */
	} else if (!device_property_read_u8_array(&spi->dev, "local-mac-address",
						 mac, ETH_ALEN) && is_valid_ether_addr(mac)) {
		eth_hw_addr_set(ndev, mac);
	} else {
		eth_hw_addr_random(ndev);
		dev_info(&spi->dev, "using a random MAC; set local-mac-address for persistence\n");
	}
	netif_carrier_off(ndev);
	ret = request_irq(spi->irq, w6300_irq, IRQF_TRIGGER_LOW | IRQF_NO_AUTOEN,
			  dev_name(&spi->dev), p);
	if (ret)
		goto free_netdev;
	ret = register_netdev(ndev);
	if (ret) {
		free_irq(spi->irq, p);
		goto free_netdev;
	}
	dev_info(&spi->dev, "%s: W6300 MACRAW, %s, clock ceiling %u Hz\n",
		 ndev->name, p->quad ? "QSPI 1-4-4" : "SPI 1-1-1", spi->max_speed_hz);
	return 0;

free_netdev:
	spi_set_drvdata(spi, NULL);
	free_netdev(ndev);
	return ret;
}

static void w6300_remove(struct spi_device *spi)
{
	struct net_device *ndev = spi_get_drvdata(spi);
	struct w6300_priv *p = netdev_priv(ndev);

	unregister_netdev(ndev); /* ndo_stop masks IRQ and cancels work if up */
	free_irq(spi->irq, p);
	cancel_delayed_work_sync(&p->service);
	free_netdev(ndev);
}

static const struct of_device_id w6300_of_match[] = {
	{ .compatible = "wiznet,w6300" },
	{ }
};
MODULE_DEVICE_TABLE(of, w6300_of_match);

static const struct spi_device_id w6300_spi_ids[] = {
	{ "w6300", 0 },
	{ }
};
MODULE_DEVICE_TABLE(spi, w6300_spi_ids);

static struct spi_driver w6300_driver = {
	.driver = {
		.name = "w6300",
		.of_match_table = w6300_of_match,
	},
	.probe = w6300_probe,
	.remove = w6300_remove,
	.id_table = w6300_spi_ids,
};
module_spi_driver(w6300_driver);

MODULE_DESCRIPTION("WIZnet W6300 SPI/QSPI MACRAW Ethernet driver with batch RX");
MODULE_AUTHOR("Lihan / seok930927");
MODULE_LICENSE("GPL");
