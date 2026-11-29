// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright 2015 Broadcom Corporation
 *
 * The Broadcom GPS SPI driver: the BCM4775x GNSS receiver's SSI link,
 * exposed as /dev/ttyBCM for Broadcom's lhd daemon, plus the /dev/bbd_*
 * nodes lhd opens next to it (bbd.c).
 *
 * Based on Google's gs201 bcm_gps_spi.c (google-modules/gps/broadcom/
 * bcm47765). Changes:
 * - GPIO descriptors, reference clock and supplies from the device tree;
 *   the chip is off at bind and powers up only when requested;
 * - 8-bit SPI words throughout (Google's switched to 32-bit words for
 *   DMA-sized transfers, which relies on its SPI controller's byte swap);
 * - the host_req interrupt is re-armed after resume only if /dev/ttyBCM is
 *   open; Google's re-armed it unconditionally;
 * - no sensor-hub (SSP), coredump or 1 Hz statistics code;
 * - an optional, one-shot link self-test for the Xiaomi variant.
 */

#include <linux/circ_buf.h>
#include <linux/debugfs.h>
#include <linux/delay.h>
#include <linux/fs.h>
#include <linux/gpio/consumer.h>
#include <linux/interrupt.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/pinctrl/consumer.h>
#include <linux/poll.h>
#include <linux/seq_file.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <linux/spi/spi.h>
#include <linux/timekeeping.h>
#include <linux/uaccess.h>

#include "bbd.h"
#include "bcm_gps_spi.h"

/* Both variants use full duplex with 2-byte packet lengths. */
#define SSI_LEN				2
#define BCM_XIAOMI_TX_ATTEMPTS		3
#define BCM_XIAOMI_RX_FALLBACK		254
#define BCM_XIAOMI_RX_EMPTY_LIMIT	3

/* Time from the supplies to nstandby, and from nstandby to the MCU */
#define BCM_POWER_ON_DELAY_US		2000
#define BCM_WAKE_TIMEOUT_MS		100
#define BCM_XIAOMI_WAKE_POLLS		100
#define BCM_XIAOMI_WAKE_REASSERT_POLLS	20
#define BCM_XIAOMI_WAKE_POLL_MS		20
#define BCM_XIAOMI_WAKE_REASSERTIONS	3
/* Stock lhd waits 255 ms after raising nstandby. */
#define BCM_XIAOMI_BOOT_DELAY_MS	255
#define BCM_PREOPEN_TIMEOUT_MS		15000

/*
 * Bring-up evidence for correlating with lhd's own log: open/close of
 * /dev/ttyBCM, power, nstandby, wake handshake failures and the first SSI
 * frames of each session. On by default while the chip is being brought up.
 */
static bool events = true;
module_param(events, bool, 0644);
MODULE_PARM_DESC(events, "Log ttyBCM open/close, power, nstandby and the first frames (default: on)");

static unsigned int event_frames = 16;
module_param(event_frames, uint, 0644);
MODULE_PARM_DESC(event_frames, "SSI frames logged per session when events=1 (default 16)");

static bool ssi_dump;
module_param(ssi_dump, bool, 0644);
MODULE_PARM_DESC(ssi_dump, "Hex-dump every SSI transfer from the next open (heavy; default: off)");

#define bcm_event(priv, fmt, ...)					\
	do {								\
		if (events)						\
			dev_info(&(priv)->spi->dev, fmt, ##__VA_ARGS__);\
	} while (0)

static const char * const bcm_supply_names[BCM_NUM_SUPPLIES] = {
	"vddcore", "vddrf", "vddaux",
};

static void bcm_on_packet_received(struct bcm_spi_priv *priv,
				   unsigned char *data, unsigned int size);

/* Keep standby, open/close and the lab probe mutually exclusive. */

static bool bcm_io_active(struct bcm_spi_priv *priv)
{
	return READ_ONCE(priv->busy) && READ_ONCE(priv->awake) &&
	       !atomic_read(&priv->suspending);
}

static void bcm_irq_enable(struct bcm_spi_priv *priv);
static void bcm_stop_io(struct bcm_spi_priv *priv);

static int bcm_power_off(struct bcm_spi_priv *priv)
{
	struct device *dev = &priv->spi->dev;
	int req_ret, standby_ret, clk_ret = 0, ret;

	lockdep_assert_held(&priv->state_lock);
	WRITE_ONCE(priv->awake, false);
	if (!priv->supplies_enabled)
		return 0;

	req_ret = gpiod_set_value_cansleep(priv->mcu_req, 0);
	standby_ret = gpiod_set_raw_value_cansleep(priv->nstandby, 0);
	priv->powered = false;
	if (priv->refclk_off) {
		clk_ret = pinctrl_select_state(priv->pinctrl, priv->refclk_off);
		if (clk_ret)
			dev_err(dev, "failed to park GNSS refclk: %d\n", clk_ret);
	}

	ret = regulator_bulk_disable(priv->num_supplies, priv->supplies);
	if (ret) {
		dev_err(dev, "failed to disable GNSS supplies: %d\n", ret);
		return ret;
	}

	priv->supplies_enabled = false;
	bcm_event(priv, "power off\n");
	return req_ret ?: standby_ret ?: clk_ret;
}

static int bcm_power_on(struct bcm_spi_priv *priv)
{
	struct device *dev = &priv->spi->dev;
	int ret;

	lockdep_assert_held(&priv->state_lock);
	if (priv->powered)
		return 0;
	/* Never acquire another vote after an incomplete shutdown. */
	if (priv->supplies_enabled)
		return -EBUSY;

	ret = gpiod_set_raw_value_cansleep(priv->nstandby, 0);
	if (ret)
		return ret;
	ret = gpiod_set_value_cansleep(priv->mcu_req, 0);
	if (ret)
		return ret;
	ret = regulator_bulk_enable(priv->num_supplies, priv->supplies);
	if (ret)
		return ret;
	priv->supplies_enabled = true;

	if (priv->refclk_on) {
		ret = pinctrl_select_state(priv->pinctrl, priv->refclk_on);
		if (ret) {
			dev_err(dev, "failed to select GNSS refclk: %d\n", ret);
			bcm_power_off(priv);
			return ret;
		}
	}

	usleep_range(BCM_POWER_ON_DELAY_US, BCM_POWER_ON_DELAY_US + 500);
	priv->powered = true;
	bcm_event(priv, "power on (supplies enabled, standby)\n");
	return 0;
}

/* lhd raises nstandby before open. Power off if its open never comes. */
static void bcm_standby_expiry(struct work_struct *work)
{
	struct bcm_spi_priv *priv = container_of(to_delayed_work(work),
						 struct bcm_spi_priv, standby_expiry);

	mutex_lock(&priv->state_lock);
	if (!priv->busy && priv->standby_deadline) {
		if (time_before(jiffies, priv->standby_deadline)) {
			mod_delayed_work(system_wq, &priv->standby_expiry,
					 priv->standby_deadline - jiffies);
		} else {
			priv->standby_deadline = 0;
			bcm_power_off(priv);
		}
	}
	mutex_unlock(&priv->state_lock);
}

static void bcm_cancel_expiry(struct bcm_spi_priv *priv)
{
	lockdep_assert_held(&priv->state_lock);
	priv->standby_deadline = 0;
	cancel_delayed_work(&priv->standby_expiry);
}

/* sysfs: the lines lhd drives itself (GpioNStdbyPath in lhd.conf/gps.xml) */

static ssize_t nstandby_show(struct device *dev,
			     struct device_attribute *attr, char *buf)
{
	struct bcm_spi_priv *priv = spi_get_drvdata(to_spi_device(dev));

	int ret = gpiod_get_raw_value_cansleep(priv->nstandby);

	if (ret < 0)
		return ret;
	return sysfs_emit(buf, "%d\n", ret);
}

static ssize_t nstandby_store(struct device *dev,
			      struct device_attribute *attr,
			      const char *buf, size_t count)
{
	struct bcm_spi_priv *priv = spi_get_drvdata(to_spi_device(dev));
	unsigned long timeout = msecs_to_jiffies(BCM_PREOPEN_TIMEOUT_MS);
	bool on = sysfs_streq(buf, "1");
	int ret;

	if (!on && !sysfs_streq(buf, "0"))
		return -EINVAL;

	mutex_lock(&priv->state_lock);
	if (on && atomic_read(&priv->suspending)) {
		ret = -EBUSY;
		goto out;
	}

	if (on) {
		ret = bcm_power_on(priv);
		if (ret)
			goto out;

		ret = gpiod_set_raw_value_cansleep(priv->nstandby, 1);
		if (ret) {
			if (!priv->busy)
				bcm_power_off(priv);
			goto out;
		}
		WRITE_ONCE(priv->awake, true);
		if (priv->busy) {
			bcm_irq_enable(priv);
			queue_work(priv->serial_wq, &priv->rxtx_work);
		} else {
			priv->standby_deadline = jiffies + timeout;
			mod_delayed_work(system_wq, &priv->standby_expiry, timeout);
		}
	} else {
		bcm_cancel_expiry(priv);
		WRITE_ONCE(priv->awake, false);
		if (!priv->busy) {
			/* Drive standby low even if the supply was already off. */
			ret = priv->supplies_enabled ? bcm_power_off(priv) :
				gpiod_set_raw_value_cansleep(priv->nstandby, 0);
		} else {
			bcm_stop_io(priv);
			ret = gpiod_set_raw_value_cansleep(priv->nstandby, 0);
		}
	}

out:
	mutex_unlock(&priv->state_lock);
	if (ret)
		return ret;
	return count;
}
static DEVICE_ATTR_RW(nstandby);

static ssize_t sspmcureq_show(struct device *dev,
			      struct device_attribute *attr, char *buf)
{
	struct bcm_spi_priv *priv = spi_get_drvdata(to_spi_device(dev));

	return sysfs_emit(buf, "%d\n",
			  gpiod_get_value_cansleep(priv->mcu_req));
}

static ssize_t sspmcureq_store(struct device *dev,
			       struct device_attribute *attr,
			       const char *buf, size_t count)
{
	struct bcm_spi_priv *priv = spi_get_drvdata(to_spi_device(dev));
	int ret;

	/* Equuleus owns MCU_REQ exclusively as part of its wake protocol. */
	if (priv->xiaomi_ssi)
		return -EOPNOTSUPP;

	ret = gpiod_set_value_cansleep(priv->mcu_req, buf[0] != '0');
	if (ret)
		return ret;
	return count;
}
static DEVICE_ATTR_RW(sspmcureq);

/* SSI framing */

static const unsigned long rx_buffer_block_size[4] = {
	32, 256, 1024 * 2, 1024 * 16
};

static unsigned long bcm_ssi_chk_pzc(struct bcm_spi_priv *priv,
				     unsigned char stat_byte)
{
	unsigned long blk_bytes = rx_buffer_block_size[(stat_byte &
			HSI_F_MOSI_CTRL_SZE_MASK) >> HSI_F_MOSI_CTRL_SZE_SHIFT];
	unsigned long blk_counts = (stat_byte & HSI_F_MOSI_CTRL_CNT_MASK) >>
			HSI_F_MOSI_CTRL_CNT_SHIFT;

	priv->rx_buffer_avail_bytes = blk_bytes * blk_counts;

	if (priv->dbg.pzc && (stat_byte & HSI_F_MOSI_CTRL_PE_MASK))
		dev_info(&priv->spi->dev, "PZC: rx stat 0x%02x (PE) avail %lu\n",
			 stat_byte, priv->rx_buffer_avail_bytes);

	return priv->rx_buffer_avail_bytes;
}

static void pk_log(struct bcm_spi_priv *priv, const char *dir,
		   const void *data, int len)
{
	if (priv->xiaomi_ssi || likely(!priv->dbg.ssi))
		return;

	print_hex_dump(KERN_INFO, dir, DUMP_PREFIX_NONE, 32, 1, data, len,
		       false);
}

int bcm_spi_sync(struct bcm_spi_priv *priv, void *tx_buf, void *rx_buf,
		 int len)
{
	struct spi_transfer xfer = {
		.tx_buf = tx_buf,
		.rx_buf = rx_buf,
		.len = len,
		.bits_per_word = 8,
	};
	int ret;

	pk_log(priv, "w ", tx_buf, len);
	ret = spi_sync_transfer(priv->spi, &xfer, 1);
	pk_log(priv, "r ", rx_buf, len);
	if (ret)
		dev_err_ratelimited(&priv->spi->dev, "spi_sync error for cmd 0x%x: %d\n",
				    ((struct bcm_ssi_tx_frame *)tx_buf)->cmd, ret);

	return ret;
}

static unsigned short bcm_ssi_get_len(unsigned char ctrl_byte,
				      unsigned char *data)
{
	if (ctrl_byte & SSI_PCKT_2B_LENGTH)
		return data[0] | (data[1] << 8);

	return data[0];
}

static void bcm_ssi_set_len(unsigned char ctrl_byte, unsigned char *data,
			    unsigned short len)
{
	if (ctrl_byte & SSI_PCKT_2B_LENGTH) {
		data[0] = len & 0xff;
		data[1] = (len >> 8) & 0xff;
	} else {
		data[0] = len;
	}
}

static int bcm_ssi_tx(struct bcm_spi_priv *priv, int length)
{
	struct bcm_ssi_tx_frame *tx = priv->tx_buf;
	struct bcm_ssi_rx_frame *rx = priv->rx_buf;
	struct bcm_spi_strm_protocol *strm = &priv->tx_strm;
	unsigned short frame_data_size = strm->frame_len - strm->ctrl_len;
	unsigned short m_write = length;
	unsigned short bytes_to_write = length;
	unsigned short n_read;
	unsigned char *data_p;
	int ret;

	tx->cmd = strm->ctrl_byte;
	if (strm->pckt_len)
		bcm_ssi_set_len(strm->ctrl_byte, tx->data, m_write);

	ret = bcm_spi_sync(priv, tx, rx, bytes_to_write + strm->ctrl_len);
	if (ret) {
		priv->ssi_tx_fail++;
		return ret;
	}

	/* Full duplex: what the chip sent while we wrote */
	data_p = rx->data + strm->pckt_len;
	n_read = bcm_ssi_get_len(strm->ctrl_byte, rx->data);
	if (n_read > frame_data_size) {
		dev_err(&priv->spi->dev, "FD n_read %u overflows frame %u\n",
			n_read, frame_data_size);
		n_read = frame_data_size;
	}
	if (m_write < n_read) {
		bcm_on_packet_received(priv, data_p, m_write);
		n_read -= m_write;
		bytes_to_write -= m_write;
		data_p += m_write + strm->fc_len;
	} else {
		bytes_to_write = n_read;
	}
	if (bytes_to_write)
		bcm_on_packet_received(priv, data_p, bytes_to_write);

	bcm_ssi_chk_pzc(priv, rx->status);

	if (events && priv->ev_frames < event_frames) {
		priv->ev_frames++;
		dev_info(&priv->spi->dev, "tx frame %u bytes, rx status 0x%02x, FD in %u\n",
			 m_write, rx->status, bytes_to_write);
	}

	return 0;
}

/*
 * Xiaomi's BCM47755 uses 0x58, with a little-endian accepted count at
 * rx->data[pckt_len + offered]. The count separates RX data before and
 * after it when the next transfer clocks extra bytes to drain that data.
 * Keep each unacknowledged byte in the ring, including on SPI errors.
 */
static int bcm_xiaomi_ssi_tx(struct bcm_spi_priv *priv, size_t offered)
{
	struct bcm_ssi_tx_frame *tx = priv->tx_buf;
	struct bcm_ssi_rx_frame *rx = priv->rx_buf;
	struct bcm_spi_strm_protocol *strm = &priv->tx_strm;
	struct circ_buf *wr = &priv->write_buf;
	u8 *tx_payload = tx->data + strm->pckt_len;
	u8 *rx_payload = rx->data + strm->pckt_len;
	size_t max_frame, max_payload, rx_pending = 0;
	int attempt, ret = -EAGAIN;

	lockdep_assert_held(&priv->wlock);
	max_frame = min_t(size_t, strm->frame_len, spi_max_transfer_size(priv->spi));
	if (max_frame <= strm->ctrl_len)
		return -EIO;
	max_payload = max_frame - strm->ctrl_len;
	offered = min(offered, max_payload);
	tx->cmd = strm->ctrl_byte;

	for (attempt = 0; attempt < BCM_XIAOMI_TX_ATTEMPTS; attempt++) {
		size_t clocked = max(offered, rx_pending);
		size_t n_read, received, before_ack, first;
		u16 accepted;

		if (!bcm_io_active(priv))
			return -ESHUTDOWN;

		first = min_t(size_t, offered, BCM_SPI_WRITE_BUF_SIZE - wr->tail);
		memcpy(tx_payload, wr->buf + wr->tail, first);
		memcpy(tx_payload + first, wr->buf, offered - first);
		memset(tx_payload + offered, 0, clocked - offered + strm->fc_len);
		bcm_ssi_set_len(strm->ctrl_byte, tx->data, offered);

		ret = bcm_spi_sync(priv, tx, rx, clocked + strm->ctrl_len);
		if (ret)
			break;

		accepted = bcm_ssi_get_len(strm->ctrl_byte, rx_payload + offered);
		if (accepted > offered) {
			dev_err_ratelimited(&priv->spi->dev,
					    "SSI ACK %u exceeds %zu offered bytes\n",
					    accepted, offered);
			ret = -EPROTO;
			break;
		}

		n_read = bcm_ssi_get_len(strm->ctrl_byte, rx->data);
		received = min(n_read, clocked);
		before_ack = min(received, offered);
		if (before_ack)
			bcm_on_packet_received(priv, rx_payload, before_ack);
		if (received > before_ack)
			bcm_on_packet_received(priv, rx_payload + offered + strm->fc_len,
					       received - before_ack);

		if (events && priv->ev_frames < event_frames) {
			priv->ev_frames++;
			dev_info(&priv->spi->dev,
				 "tx frame %zu bytes, SSI ACK %u, FD in %zu\n",
				 offered, accepted, received);
		}

		wr->tail = (wr->tail + accepted) & (BCM_SPI_WRITE_BUF_SIZE - 1);
		offered -= accepted;
		if (!offered)
			return 0;

		/* Clock more RX data on the next attempt, but never past the buffer. */
		rx_pending = min(n_read - received, max_payload);
		ret = -EAGAIN;
	}

	priv->ssi_tx_fail++;
	if (ret == -EAGAIN)
		dev_warn_ratelimited(&priv->spi->dev,
				     "SSI TX stalled with %zu bytes unacknowledged\n",
				     offered);

	return ret;
}

static int bcm_ssi_rx(struct bcm_spi_priv *priv, size_t *length)
{
	struct bcm_ssi_tx_frame *tx = priv->tx_buf;
	struct bcm_ssi_rx_frame *rx = priv->rx_buf;
	struct circ_buf *rd_circ = &priv->read_buf;
	struct bcm_spi_strm_protocol *strm = &priv->rx_strm;
	unsigned short ctrl_len = strm->pckt_len + 1;	/* + status byte */
	unsigned short payload_len;
	size_t max_frame = strm->frame_len;

	if (priv->xiaomi_ssi) {
		max_frame = min(max_frame, spi_max_transfer_size(priv->spi));
		if (max_frame <= ctrl_len)
			return -EIO;
	}

	bcm_ssi_set_len(strm->ctrl_byte, tx->data, 0);
	tx->cmd = strm->ctrl_byte;
	rx->status = 0;
	if (bcm_spi_sync(priv, tx, rx, ctrl_len))
		return -EIO;

	if (!priv->xiaomi_ssi)
		bcm_ssi_chk_pzc(priv, rx->status);

	payload_len = bcm_ssi_get_len(strm->ctrl_byte, rx->data);
	if (!payload_len) {
		if (!priv->xiaomi_ssi) {
			if (events)
				dev_info_ratelimited(&priv->spi->dev,
						     "host_req but RX length 0 (status 0x%02x)\n",
						     rx->status);
			return -EAGAIN;
		}

		/* Xiaomi clocks one fallback frame even with an empty header. */
		payload_len = BCM_XIAOMI_RX_FALLBACK;
	}

	*length = min_t(size_t, max_frame - ctrl_len, payload_len);

	/* Slow down if lhd is not keeping up (half the ring is full) */
	if (CIRC_CNT(rd_circ->head, rd_circ->tail, BCM_SPI_READ_BUF_SIZE) >
	    BCM_SPI_READ_BUF_SIZE / 2) {
		msleep(DELAY_FOR_SYSTEM_OVERLOADED_MS);
		if (*length >= READ_SIZE_FOR_SYSTEM_OVERLOADED)
			*length = READ_SIZE_FOR_SYSTEM_OVERLOADED;
	}

	memset(tx->data, 0, *length + ctrl_len - 1);
	if (bcm_spi_sync(priv, tx, rx, *length + ctrl_len))
		return -EIO;

	payload_len = bcm_ssi_get_len(strm->ctrl_byte, rx->data);
	if (payload_len < *length)
		*length = payload_len;

	if ((!priv->xiaomi_ssi || *length) && events &&
	    priv->ev_frames < event_frames) {
		priv->ev_frames++;
		dev_info(&priv->spi->dev, "rx frame %zu bytes, status 0x%02x\n",
			 *length, rx->status);
	}

	return 0;
}

static void bcm_check_overrun(struct bcm_spi_priv *priv, size_t avail)
{
	unsigned long now = jiffies;

	if (!avail)
		return;

	if (time_before(now, priv->last_tick + msecs_to_jiffies(100))) {
		priv->skip_count++;
		return;
	}

	if (priv->skip_count)
		dev_err(&priv->spi->dev, "%lu messages skipped\n",
			priv->skip_count);
	dev_err(&priv->spi->dev, "input overrun by %zu bytes\n", avail);
	priv->skip_count = 0;
	priv->last_tick = now;
}

static void bcm_on_packet_received(struct bcm_spi_priv *priv,
				   unsigned char *data, unsigned int size)
{
	struct circ_buf *rd_circ = &priv->read_buf;
	size_t written = 0, avail = size;

	mutex_lock(&priv->rlock);
	while (avail > 0 && CIRC_SPACE(rd_circ->head, rd_circ->tail,
				       BCM_SPI_READ_BUF_SIZE)) {
		size_t space_to_end = CIRC_SPACE_TO_END(rd_circ->head,
				rd_circ->tail, BCM_SPI_READ_BUF_SIZE);
		size_t copied = min(space_to_end, avail);

		memcpy(rd_circ->buf + rd_circ->head, data + written, copied);
		avail -= copied;
		written += copied;
		rd_circ->head = (rd_circ->head + copied) &
				(BCM_SPI_READ_BUF_SIZE - 1);
	}
	priv->packet_received += size;
	mutex_unlock(&priv->rlock);

	wake_up(&priv->poll_wait);
	bcm_check_overrun(priv, avail);
}

/* Keep Xiaomi's slower stock polling and at most three request pulses. */
static bool bcm_xiaomi_hello(struct bcm_spi_priv *priv, bool streaming)
{
	int poll, retries = 0, resp;

	resp = gpiod_set_value_cansleep(priv->mcu_req, 1);
	if (resp)
		goto error;

	for (poll = 0; poll <= BCM_XIAOMI_WAKE_POLLS; poll++) {
		if (streaming && !bcm_io_active(priv))
			goto fail;

		resp = gpiod_get_value_cansleep(priv->mcu_resp);
		if (resp > 0)
			return true;
		if (resp < 0)
			break;

		if (poll && poll % BCM_XIAOMI_WAKE_REASSERT_POLLS == 0 &&
		    retries < BCM_XIAOMI_WAKE_REASSERTIONS) {
			retries++;
			resp = gpiod_set_value_cansleep(priv->mcu_req, 0);
			if (resp)
				break;
			msleep(BCM_XIAOMI_WAKE_POLL_MS);
			if (streaming && !bcm_io_active(priv))
				goto fail;
			resp = gpiod_set_value_cansleep(priv->mcu_req, 1);
			if (resp)
				break;
			msleep(BCM_XIAOMI_WAKE_POLL_MS);
		}
		if (poll < BCM_XIAOMI_WAKE_POLLS)
			msleep(BCM_XIAOMI_WAKE_POLL_MS);
	}
error:
	dev_err_ratelimited(&priv->spi->dev,
			    "MCU_RESP did not answer MCU_REQ (last status %d)\n", resp);
fail:
	gpiod_set_value_cansleep(priv->mcu_req, 0);
	return false;
}

/* Wake the chip's MCU: raise mcu_req until it answers on mcu_resp. */
static bool bcm477x_hello(struct bcm_spi_priv *priv, bool streaming)
{
	int count = 0;

	if (priv->xiaomi_ssi)
		return bcm_xiaomi_hello(priv, streaming);

	gpiod_set_value_cansleep(priv->mcu_req, 1);
	while (!gpiod_get_value_cansleep(priv->mcu_resp)) {
		if (count++ > BCM_WAKE_TIMEOUT_MS) {
			gpiod_set_value_cansleep(priv->mcu_req, 0);
			dev_err_ratelimited(&priv->spi->dev,
					    "MCU_RESP does not answer MCU_REQ (nstandby %d)\n",
					    gpiod_get_raw_value_cansleep(priv->nstandby));
			return false;
		}

		usleep_range(1000, 2000);
		if (gpiod_get_value_cansleep(priv->mcu_resp))
			break;

		/* Toggle the request every 20 tries, as Google's */
		if (count % 20 == 0) {
			gpiod_set_value_cansleep(priv->mcu_req, 0);
			usleep_range(1000, 2000);
			gpiod_set_value_cansleep(priv->mcu_req, 1);
			usleep_range(1000, 2000);
		}
	}

	return true;
}

static void bcm477x_bye(struct bcm_spi_priv *priv)
{
	gpiod_set_value_cansleep(priv->mcu_req, 0);
}

static void bcm_irq_enable(struct bcm_spi_priv *priv)
{
	unsigned long flags;

	spin_lock_irqsave(&priv->irq_lock, flags);
	if (bcm_io_active(priv) && !atomic_xchg(&priv->irq_enabled, 1))
		enable_irq(priv->irq);
	spin_unlock_irqrestore(&priv->irq_lock, flags);
}

static void bcm_irq_disable(struct bcm_spi_priv *priv)
{
	unsigned long flags;

	spin_lock_irqsave(&priv->irq_lock, flags);
	if (atomic_xchg(&priv->irq_enabled, 0))
		disable_irq_nosync(priv->irq);
	spin_unlock_irqrestore(&priv->irq_lock, flags);
}

static void bcm_stop_io(struct bcm_spi_priv *priv)
{
	bcm_irq_disable(priv);
	synchronize_irq(priv->irq);
	cancel_work_sync(&priv->rxtx_work);
}

static void bcm_rxtx_work_func(struct work_struct *work)
{
	struct bcm_spi_priv *priv = container_of(work, struct bcm_spi_priv,
						 rxtx_work);
	struct circ_buf *rd_circ = &priv->read_buf;
	struct circ_buf *wr_circ = &priv->write_buf;
	struct bcm_spi_strm_protocol *strm = &priv->tx_strm;
	unsigned short rx_pckt_len = priv->rx_strm.pckt_len;
	int wait_for_pzc = 0, empty_reads = 0;
	bool stalled = false;

	if (!bcm_io_active(priv))
		return;

	/* A userspace write can also start this worker with IRQ enabled. */
	if (priv->xiaomi_ssi)
		bcm_irq_disable(priv);

	if (!bcm477x_hello(priv, true)) {
		stalled = true;
		goto out;
	}

	do {
		size_t avail = 0, written = 0;
		bool xiaomi_rx_empty = false;
		int host_req, ret = 0;

		if (!bcm_io_active(priv))
			break;

		/* Read first */
		host_req = gpiod_get_value_cansleep(priv->host_req);
		if (priv->xiaomi_ssi && host_req < 0) {
			stalled = true;
			break;
		}
		if (host_req || wait_for_pzc) {
			wait_for_pzc = 0;
			ret = bcm_ssi_rx(priv, &avail);
			if (ret == -EIO) {
				stalled = true;
				break;
			}
			if (!ret && (!priv->xiaomi_ssi || avail)) {
				empty_reads = 0;
				bcm_on_packet_received(priv,
					priv->rx_buf->data + rx_pckt_len,
					avail);
			} else if (priv->xiaomi_ssi) {
				xiaomi_rx_empty = true;
			}
		} else if (priv->xiaomi_ssi) {
			empty_reads = 0;
		}

		/* Then write */
		avail = CIRC_CNT(wr_circ->head, wr_circ->tail,
				 BCM_SPI_WRITE_BUF_SIZE);
		if (!avail) {
			if (xiaomi_rx_empty && ++empty_reads >= BCM_XIAOMI_RX_EMPTY_LIMIT) {
				dev_warn_ratelimited(&priv->spi->dev,
						     "host_req with no SSI RX data\n");
				stalled = true;
				break;
			}
			continue;
		}

		mutex_lock(&priv->wlock);
		if (avail > strm->frame_len - strm->ctrl_len)
			avail = strm->frame_len - strm->ctrl_len;

		if (priv->xiaomi_ssi) {
			ret = bcm_xiaomi_ssi_tx(priv, avail);
			mutex_unlock(&priv->wlock);
			if (ret) {
				stalled = true;
				break;
			}
			empty_reads = 0;
			wake_up(&priv->poll_wait);
			continue;
		}

		/*
		 * Don't send more than the chip's receive ring can take
		 * (its "PZC" status). When it is full, read and retry.
		 */
		if (avail > priv->rx_buffer_avail_bytes) {
			if (priv->rx_buffer_avail_bytes)
				priv->ssi_tx_pzc_retries++;
			else
				priv->ssi_tx_pzc_retry_delays++;

			if (!priv->rx_buffer_avail_bytes && priv->dbg.rng) {
				u32 regval32[3];

				bcm_ireg_read(priv, "RNGDMA_RX",
					      HSI_RNGDMA_RX_SW_ADDR_OFFSET,
					      regval32, 3);
			}
			avail = priv->rx_buffer_avail_bytes;
			usleep_range(1000, 2000);
			wait_for_pzc = 1;
		}

		while (avail > 0) {
			size_t cnt_to_end = CIRC_CNT_TO_END(wr_circ->head,
					wr_circ->tail, BCM_SPI_WRITE_BUF_SIZE);
			size_t copied = min(cnt_to_end, avail);

			memcpy(priv->tx_buf->data + strm->pckt_len + written,
			       wr_circ->buf + wr_circ->tail, copied);
			avail -= copied;
			written += copied;
			wr_circ->tail = (wr_circ->tail + copied) &
					(BCM_SPI_WRITE_BUF_SIZE - 1);
		}

		if (written)
			ret = bcm_ssi_tx(priv, written);
		mutex_unlock(&priv->wlock);
		if (ret)
			break;

		/* Wake lhd only once the ring is 1/8 full while looping */
		if (CIRC_CNT(rd_circ->head, rd_circ->tail,
			     BCM_SPI_READ_BUF_SIZE) > BCM_SPI_READ_BUF_SIZE / 8)
			wake_up(&priv->poll_wait);
	} while (bcm_io_active(priv) &&
		 (gpiod_get_value_cansleep(priv->host_req) ||
		  CIRC_CNT(wr_circ->head, wr_circ->tail,
			   BCM_SPI_WRITE_BUF_SIZE)));

	bcm477x_bye(priv);
out:
	wake_up(&priv->poll_wait);

	if (bcm_io_active(priv)) {
		/* A stuck level must not start an unbounded retry loop. */
		if (priv->xiaomi_ssi && stalled &&
		    gpiod_get_value_cansleep(priv->host_req) != 0)
			return; /* The next write, resume, or reopen can retry. */
		bcm_irq_enable(priv);
	}
}

static irqreturn_t bcm_irq_handler(int irq, void *data)
{
	struct bcm_spi_priv *priv = data;

	/* Level interrupt: off until the worker has drained the chip */
	spin_lock(&priv->irq_lock);
	if (atomic_xchg(&priv->irq_enabled, 0))
		disable_irq_nosync(priv->irq);
	spin_unlock(&priv->irq_lock);

	if (bcm_io_active(priv))
		queue_work(priv->serial_wq, &priv->rxtx_work);

	return IRQ_HANDLED;
}

/* /dev/ttyBCM */

static void bcm_ssi_init_strm(struct bcm_spi_priv *priv)
{
	struct bcm_spi_strm_protocol *strm;
	unsigned char len_mask = SSI_LEN == 2 ? SSI_PCKT_2B_LENGTH :
						SSI_PCKT_1B_LENGTH;

	strm = &priv->tx_strm;
	strm->pckt_len = SSI_LEN;
	strm->fc_len = priv->xiaomi_ssi ? SSI_LEN : 0;
	strm->ctrl_len = strm->pckt_len + strm->fc_len + 1;	/* + cmd */
	strm->frame_len = SSI_LEN == 2 ? MAX_SPI_FRAME_LEN :
					 MAX_SPI_DREG_FRAME_LEN;
	strm->ctrl_byte = SSI_MODE_FULL_DUPLEX | SSI_MODE_STREAM | len_mask |
			  SSI_WRITE_TRANS;
	if (priv->xiaomi_ssi)
		strm->ctrl_byte |= SSI_FLOW_CONTROL_ENABLED;

	strm = &priv->rx_strm;
	strm->pckt_len = SSI_LEN;
	strm->fc_len = 0;
	strm->ctrl_len = strm->pckt_len + strm->fc_len + 1;	/* + status */
	strm->frame_len = SSI_LEN == 2 ? MAX_SPI_FRAME_LEN :
					 MAX_SPI_DREG_FRAME_LEN;
	/*
	 * Google's picks SSI_READ_TRANS here (its "SSI_MODE ==
	 * SSI_MODE_FULL_DUPLEX" test compares 1 with 0x40), so the read
	 * command byte stock sends is 0x70. Keep that.
	 */
	strm->ctrl_byte = SSI_MODE_FULL_DUPLEX | SSI_MODE_STREAM | len_mask |
			  SSI_READ_TRANS;
}

static int bcm_spi_open(struct inode *inode, struct file *filp)
{
	struct bcm_spi_priv *priv = container_of(filp->private_data,
						 struct bcm_spi_priv, misc);
	int ret;

	mutex_lock(&priv->state_lock);
	if (priv->busy || atomic_read(&priv->suspending)) {
		ret = -EBUSY;
		goto out;
	}

	ret = bcm_power_on(priv);
	if (ret)
		goto out;

	bcm_cancel_expiry(priv);
	priv->read_buf.head = priv->read_buf.tail = 0;
	priv->write_buf.head = priv->write_buf.tail = 0;
	priv->packet_received = 0;
	priv->ssi_tx_fail = 0;
	priv->ssi_tx_pzc_retries = 0;
	priv->ssi_tx_pzc_retry_delays = 0;
	priv->rx_buffer_avail_bytes = HSI_PZC_MAX_RX_BUFFER;
	priv->ev_frames = 0;
	priv->dbg.ssi = ssi_dump;
	bcm_ssi_init_strm(priv);
	bcm_event(priv, "ttyBCM opened by %s[%d]\n", current->comm,
		  task_pid_nr(current));

	filp->private_data = priv;
	WRITE_ONCE(priv->busy, true);
	bcm_irq_enable(priv);
	if (!priv->xiaomi_ssi)
		priv->irq_wake = !enable_irq_wake(priv->irq);

out:
	mutex_unlock(&priv->state_lock);
	return ret;
}

static int bcm_spi_release(struct inode *inode, struct file *filp)
{
	struct bcm_spi_priv *priv = filp->private_data;

	mutex_lock(&priv->state_lock);
	WRITE_ONCE(priv->busy, false);
	bcm_stop_io(priv);
	if (priv->irq_wake) {
		disable_irq_wake(priv->irq);
		priv->irq_wake = false;
	}
	bcm_event(priv, "ttyBCM closed after %lu bytes in, %d tx failures\n",
		  priv->packet_received, priv->ssi_tx_fail);
	bcm_power_off(priv);
	mutex_unlock(&priv->state_lock);

	return 0;
}

static ssize_t bcm_spi_read(struct file *filp, char __user *buf,
			    size_t size, loff_t *ppos)
{
	struct bcm_spi_priv *priv = filp->private_data;
	struct circ_buf *circ = &priv->read_buf;
	size_t rd_size = 0;

	mutex_lock(&priv->rlock);
	while (size > 0 && CIRC_CNT(circ->head, circ->tail,
				    BCM_SPI_READ_BUF_SIZE)) {
		size_t cnt_to_end = CIRC_CNT_TO_END(circ->head, circ->tail,
						    BCM_SPI_READ_BUF_SIZE);
		size_t copied = min(cnt_to_end, size);

		if (copy_to_user(buf + rd_size, circ->buf + circ->tail,
				 copied)) {
			mutex_unlock(&priv->rlock);
			return -EFAULT;
		}
		size -= copied;
		rd_size += copied;
		circ->tail = (circ->tail + copied) &
			     (BCM_SPI_READ_BUF_SIZE - 1);
	}
	mutex_unlock(&priv->rlock);

	return rd_size;
}

static ssize_t bcm_spi_write(struct file *filp, const char __user *buf,
			     size_t size, loff_t *ppos)
{
	struct bcm_spi_priv *priv = filp->private_data;
	struct circ_buf *circ = &priv->write_buf;
	size_t wr_size = 0;

	mutex_lock(&priv->wlock);
	while (size > 0 && CIRC_SPACE(circ->head, circ->tail,
				      BCM_SPI_WRITE_BUF_SIZE)) {
		size_t space_to_end = CIRC_SPACE_TO_END(circ->head,
				circ->tail, BCM_SPI_WRITE_BUF_SIZE);
		size_t copied = min(space_to_end, size);

		if (copy_from_user(circ->buf + circ->head, buf + wr_size,
				   copied)) {
			mutex_unlock(&priv->wlock);
			return -EFAULT;
		}
		size -= copied;
		wr_size += copied;
		circ->head = (circ->head + copied) &
			     (BCM_SPI_WRITE_BUF_SIZE - 1);
	}
	mutex_unlock(&priv->wlock);

	if (bcm_io_active(priv))
		queue_work(priv->serial_wq, &priv->rxtx_work);

	return wr_size;
}

static __poll_t bcm_spi_poll(struct file *filp, poll_table *wait)
{
	struct bcm_spi_priv *priv = filp->private_data;
	struct circ_buf *rd = &priv->read_buf;
	struct circ_buf *wr = &priv->write_buf;
	__poll_t mask = 0;

	poll_wait(filp, &priv->poll_wait, wait);

	if (CIRC_CNT(rd->head, rd->tail, BCM_SPI_READ_BUF_SIZE))
		mask |= EPOLLIN | EPOLLRDNORM;
	if (CIRC_SPACE(wr->head, wr->tail, BCM_SPI_WRITE_BUF_SIZE))
		mask |= EPOLLOUT | EPOLLWRNORM;

	return mask;
}

static const struct file_operations bcm_spi_fops = {
	.owner		= THIS_MODULE,
	.open		= bcm_spi_open,
	.release	= bcm_spi_release,
	.read		= bcm_spi_read,
	.write		= bcm_spi_write,
	.poll		= bcm_spi_poll,
	.llseek		= noop_llseek,
};

#if IS_ENABLED(CONFIG_BCM4775X_GNSS_LINK_TEST)
/* Reading link_test returns cached status; it never starts a transaction. */
static ssize_t link_test_show(struct device *dev, struct device_attribute *attr,
			      char *buf)
{
	struct bcm_spi_priv *priv = dev_get_drvdata(dev);
	ssize_t len;

	mutex_lock(&priv->state_lock);
	if (!priv->probe_ran) {
		len = sysfs_emit(buf, "not run\n");
	} else {
		len = sysfs_emit(buf, "mcu_resp: %s\nHSI_STATUS: 0x%02x\n"
				 "HSI_ERROR_STATUS: 0x%02x\nresult: %d\npower_off: %d\n",
				 priv->probe_awake ? "answered" : "no answer",
				 priv->probe_status, priv->probe_error,
				 priv->probe_result, priv->probe_power_off);
	}
	mutex_unlock(&priv->state_lock);
	return len;
}

static ssize_t link_test_store(struct device *dev, struct device_attribute *attr,
			       const char *buf, size_t count)
{
	struct bcm_spi_priv *priv = dev_get_drvdata(dev);
	int ret, off;

	if (!sysfs_streq(buf, "1"))
		return -EINVAL;

	mutex_lock(&priv->state_lock);
	if (priv->probe_ran) {
		ret = -EALREADY;
		goto unlock;
	}
	if (priv->busy || priv->supplies_enabled || atomic_read(&priv->suspending)) {
		ret = -EBUSY;
		goto unlock;
	}

	priv->probe_ran = true;
	priv->probe_status = 0xff;
	priv->probe_error = 0xff;
	ret = bcm_power_on(priv);
	if (ret)
		goto power_off;

	ret = gpiod_set_raw_value_cansleep(priv->nstandby, 1);
	if (ret)
		goto power_off;
	msleep(BCM_XIAOMI_BOOT_DELAY_MS);
	priv->probe_awake = bcm477x_hello(priv, false);
	if (!priv->probe_awake) {
		ret = -ETIMEDOUT;
		goto power_off;
	}

	ret = bcm_dreg_read(priv, "HSI_STATUS", HSI_STATUS, &priv->probe_status, 1);
	if (ret == 1)
		ret = bcm_dreg_read(priv, "HSI_ERROR_STATUS", HSI_ERROR_STATUS,
				    &priv->probe_error, 1);
	if (ret >= 0)
		ret = ret == 1 && priv->probe_status != 0xff &&
			!priv->probe_error ? 0 : -EIO;

power_off:
	priv->probe_result = ret;
	off = bcm_power_off(priv);
	priv->probe_power_off = off;
	ret = off ?: ret;

unlock:
	mutex_unlock(&priv->state_lock);
	if (ret)
		return ret;
	return count;
}
static DEVICE_ATTR(link_test, 0600, link_test_show, link_test_store);

static struct attribute *bcm_link_attrs[] = {
	&dev_attr_link_test.attr,
	NULL
};

static umode_t bcm_link_attr_visible(struct kobject *kobj, struct attribute *attr,
				     int index)
{
	struct bcm_spi_priv *priv = dev_get_drvdata(kobj_to_dev(kobj));

	return priv->xiaomi_ssi ? attr->mode : 0;
}

static const struct attribute_group bcm_link_group = {
	.attrs = bcm_link_attrs,
	.is_visible = bcm_link_attr_visible,
};
#endif

static struct attribute *bcm_spi_attrs[] = {
	&dev_attr_nstandby.attr,
	&dev_attr_sspmcureq.attr,
	NULL
};

static const struct attribute_group bcm_spi_group = {
	.attrs = bcm_spi_attrs,
};

static const struct attribute_group *bcm_spi_groups[] = {
	&bcm_spi_group,
#if IS_ENABLED(CONFIG_BCM4775X_GNSS_LINK_TEST)
	&bcm_link_group,
#endif
	NULL
};

static int bcm_pins_show(struct seq_file *s, void *unused)
{
	struct bcm_spi_priv *priv = s->private;

	mutex_lock(&priv->state_lock);
	seq_printf(s, "powered: %d\nsupply_vote: %d\nnstandby: %d\nmcu_req: %d\nmcu_resp: %d\nhost_req: %d\nirq_enabled: %d\n",
		   priv->powered, priv->supplies_enabled,
		   gpiod_get_raw_value_cansleep(priv->nstandby),
		   gpiod_get_value_cansleep(priv->mcu_req),
		   gpiod_get_value_cansleep(priv->mcu_resp),
		   gpiod_get_value_cansleep(priv->host_req),
		   atomic_read(&priv->irq_enabled));
	seq_printf(s, "rx_bytes: %lu\ntx_fail: %d\npzc_retries: %d\npzc_delays: %d\n",
		   READ_ONCE(priv->packet_received), READ_ONCE(priv->ssi_tx_fail),
		   READ_ONCE(priv->ssi_tx_pzc_retries),
		   READ_ONCE(priv->ssi_tx_pzc_retry_delays));
	mutex_unlock(&priv->state_lock);

	return 0;
}
DEFINE_SHOW_ATTRIBUTE(bcm_pins);

/* SPI driver */

static int bcm_spi_suspend(struct device *dev)
{
	struct bcm_spi_priv *priv = spi_get_drvdata(to_spi_device(dev));
	int ret = 0;

	mutex_lock(&priv->state_lock);
	atomic_set(&priv->suspending, 1);
	bcm_stop_io(priv);
	if (!priv->busy) {
		bcm_cancel_expiry(priv);
		ret = bcm_power_off(priv);
		if (ret)
			atomic_set(&priv->suspending, 0);
	}
	mutex_unlock(&priv->state_lock);
	return ret;
}

static int bcm_spi_resume(struct device *dev)
{
	struct bcm_spi_priv *priv = spi_get_drvdata(to_spi_device(dev));

	mutex_lock(&priv->state_lock);
	atomic_set(&priv->suspending, 0);
	if (bcm_io_active(priv)) {
		bcm_irq_enable(priv);
		if (READ_ONCE(priv->write_buf.head) != READ_ONCE(priv->write_buf.tail))
			queue_work(priv->serial_wq, &priv->rxtx_work);
	}
	mutex_unlock(&priv->state_lock);
	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(bcm_spi_pm_ops, bcm_spi_suspend,
				bcm_spi_resume);

static int bcm_get_power_resources(struct device *dev,
				   struct bcm_spi_priv *priv)
{
	bool equuleus = of_device_is_compatible(dev->of_node,
					       "brcm,bcm47755-gnss");
	int i, ret;

	priv->xiaomi_ssi = equuleus;
	if (equuleus) {
		if (!of_find_property(dev->of_node, "vdd-supply", NULL))
			return -EINVAL;
		priv->num_supplies = 1;
		priv->supplies[0].supply = "vdd";
	} else {
		priv->num_supplies = ARRAY_SIZE(bcm_supply_names);
		for (i = 0; i < priv->num_supplies; i++)
			priv->supplies[i].supply = bcm_supply_names[i];
	}

	ret = devm_regulator_bulk_get(dev, priv->num_supplies, priv->supplies);
	if (ret || !equuleus)
		return ret;

	priv->pinctrl = devm_pinctrl_get(dev);
	if (IS_ERR(priv->pinctrl))
		return PTR_ERR(priv->pinctrl);

	priv->refclk_on = pinctrl_lookup_state(priv->pinctrl, "refclk-on");
	if (IS_ERR(priv->refclk_on))
		return PTR_ERR(priv->refclk_on);

	priv->refclk_off = pinctrl_lookup_state(priv->pinctrl, "refclk-off");
	if (IS_ERR(priv->refclk_off))
		return PTR_ERR(priv->refclk_off);

	return pinctrl_select_state(priv->pinctrl, priv->refclk_off);
}

static int bcm_spi_probe(struct spi_device *spi)
{
	struct device *dev = &spi->dev;
	struct bcm_spi_priv *priv;
	int ret;

	priv = kvzalloc(sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;

	priv->spi = spi;
	spi_set_drvdata(spi, priv);

	spi->bits_per_word = 8;
	ret = spi_setup(spi);
	if (ret)
		goto err_free;

	/* All lines start low: chip in standby, no wake request. */
	priv->nstandby = devm_gpiod_get(dev, "nstandby", GPIOD_ASIS);
	if (IS_ERR(priv->nstandby)) {
		ret = PTR_ERR(priv->nstandby);
		goto err_free;
	}
	ret = gpiod_direction_output_raw(priv->nstandby, 0);
	if (ret)
		goto err_free;

	priv->mcu_req = devm_gpiod_get(dev, "mcu-req", GPIOD_OUT_LOW);
	if (IS_ERR(priv->mcu_req)) {
		ret = PTR_ERR(priv->mcu_req);
		goto err_free;
	}

	priv->mcu_resp = devm_gpiod_get(dev, "mcu-resp", GPIOD_IN);
	if (IS_ERR(priv->mcu_resp)) {
		ret = PTR_ERR(priv->mcu_resp);
		goto err_free;
	}

	priv->host_req = devm_gpiod_get(dev, "host-req", GPIOD_IN);
	if (IS_ERR(priv->host_req)) {
		ret = PTR_ERR(priv->host_req);
		goto err_free;
	}

	priv->irq = spi->irq > 0 ? spi->irq : gpiod_to_irq(priv->host_req);
	if (priv->irq < 0) {
		ret = priv->irq;
		goto err_free;
	}

	ret = bcm_get_power_resources(dev, priv);
	if (ret)
		goto err_free;

	priv->tx_buf = devm_kzalloc(dev, sizeof(*priv->tx_buf), GFP_KERNEL);
	priv->rx_buf = devm_kzalloc(dev, sizeof(*priv->rx_buf), GFP_KERNEL);
	if (!priv->tx_buf || !priv->rx_buf) {
		ret = -ENOMEM;
		goto err_free;
	}

	init_waitqueue_head(&priv->poll_wait);
	priv->read_buf.buf = priv->_read_buf;
	priv->write_buf.buf = priv->_write_buf;
	mutex_init(&priv->rlock);
	mutex_init(&priv->wlock);
	mutex_init(&priv->state_lock);
	INIT_DELAYED_WORK(&priv->standby_expiry, bcm_standby_expiry);
	spin_lock_init(&priv->irq_lock);
	atomic_set(&priv->irq_enabled, 0);
	atomic_set(&priv->suspending, 0);
	INIT_WORK(&priv->rxtx_work, bcm_rxtx_work_func);

	priv->serial_wq = alloc_workqueue("bcm477x_wq",
					  WQ_HIGHPRI | WQ_UNBOUND |
					  WQ_MEM_RECLAIM, 1);
	if (!priv->serial_wq) {
		ret = -ENOMEM;
		goto err_free;
	}

	ret = request_irq(priv->irq, bcm_irq_handler,
			  IRQF_TRIGGER_HIGH | IRQF_NO_AUTOEN, "ttyBCM", priv);
	if (ret)
		goto err_wq;

	priv->bbd = bbd_init(dev, &priv->dbg);
	if (IS_ERR(priv->bbd)) {
		ret = PTR_ERR(priv->bbd);
		goto err_irq;
	}

	priv->misc.minor = MISC_DYNAMIC_MINOR;
	priv->misc.name = "ttyBCM";
	priv->misc.fops = &bcm_spi_fops;
	priv->misc.parent = dev;
	priv->misc.mode = 0600;
	ret = misc_register(&priv->misc);
	if (ret)
		goto err_bbd;

	priv->debugfs = debugfs_create_dir(dev_name(dev), NULL);
	debugfs_create_file("pins", 0400, priv->debugfs, priv,
			    &bcm_pins_fops);

	dev_info(dev, "BCM4775x GNSS (%s SSI), irq %d; powered off at bind\n",
		 priv->xiaomi_ssi ? "Xiaomi" : "standard", priv->irq);

	return 0;

err_bbd:
	bbd_exit(priv->bbd);
err_irq:
	free_irq(priv->irq, priv);
err_wq:
	destroy_workqueue(priv->serial_wq);
err_free:
	kvfree(priv);
	return dev_err_probe(dev, ret, "probe failed\n");
}

static void bcm_spi_teardown(struct bcm_spi_priv *priv)
{
	mutex_lock(&priv->state_lock);
	atomic_set(&priv->suspending, 1);
	bcm_cancel_expiry(priv);
	bcm_stop_io(priv);
	if (priv->irq_wake) {
		disable_irq_wake(priv->irq);
		priv->irq_wake = false;
	}
	bcm_power_off(priv);
	mutex_unlock(&priv->state_lock);
	cancel_delayed_work_sync(&priv->standby_expiry);
}

static void bcm_spi_remove(struct spi_device *spi)
{
	struct bcm_spi_priv *priv = spi_get_drvdata(spi);

	debugfs_remove_recursive(priv->debugfs);
	misc_deregister(&priv->misc);
	bcm_spi_teardown(priv);
	bbd_exit(priv->bbd);
	free_irq(priv->irq, priv);
	destroy_workqueue(priv->serial_wq);
	kvfree(priv);
}

static void bcm_spi_shutdown(struct spi_device *spi)
{
	bcm_spi_teardown(spi_get_drvdata(spi));
}

static const struct of_device_id bcm_spi_of_match[] = {
	{ .compatible = "brcm,bcm4775-gnss" },
	{ .compatible = "brcm,bcm47755-gnss" },
	{ }
};
MODULE_DEVICE_TABLE(of, bcm_spi_of_match);

static const struct spi_device_id bcm_spi_id[] = {
	{ "bcm4775-gnss" },
	{ "bcm47755-gnss" },
	{ }
};
MODULE_DEVICE_TABLE(spi, bcm_spi_id);

static struct spi_driver bcm_spi_driver = {
	.driver = {
		.name = "bcm4775x-gnss",
		.of_match_table = bcm_spi_of_match,
		.pm = pm_sleep_ptr(&bcm_spi_pm_ops),
		.dev_groups = bcm_spi_groups,
		.suppress_bind_attrs = true,
	},
	.id_table = bcm_spi_id,
	.probe = bcm_spi_probe,
	.remove = bcm_spi_remove,
	.shutdown = bcm_spi_shutdown,
};
module_spi_driver(bcm_spi_driver);

MODULE_DESCRIPTION("Broadcom BCM4775x GNSS SPI/SSI bridge for lhd");
MODULE_LICENSE("GPL");
