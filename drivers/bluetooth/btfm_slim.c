// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2016-2021, The Linux Foundation. All rights reserved.
 */

#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/of_gpio.h>
#include <linux/delay.h>
#include <linux/gpio.h>
#include <linux/debugfs.h>
#include <linux/ratelimit.h>
#include <linux/slab.h>
#include <linux/fs.h>
#include <linux/btpower.h>
#include <linux/timekeeping.h>
#include <sound/pcm.h>
#include <sound/pcm_params.h>
#include <sound/soc.h>
#include <sound/soc-dapm.h>
#include <sound/tlv.h>
#include "btfm_slim.h"
#include "btfm_slim_slave.h"
#define DELAY_FOR_PORT_OPEN_MS	200
#define SLIM_MANF_ID_QCOM	0x217
#define SLIM_PROD_CODE		0x221
#define BT_CMD_SLIM_TEST		0xbfac

struct class *btfm_slim_class;
static int btfm_slim_major;

struct btfmslim *btfm_slim_drv_data;

int btfm_slim_write(struct btfmslim *btfmslim,
		uint16_t reg, uint8_t reg_val, uint8_t pgd)
{
	int ret = -1;
	uint32_t reg_addr;
	int slim_write_tries = SLIM_SLAVE_RW_MAX_TRIES;

	BTFMSLIM_INFO("Write to %s", pgd?"PGD":"IFD");
	reg_addr = SLIM_SLAVE_REG_OFFSET + reg;

	for ( ; slim_write_tries != 0; slim_write_tries--) {
		mutex_lock(&btfmslim->xfer_lock);
		ret = slim_writeb(pgd ? btfmslim->slim_pgd :
			&btfmslim->slim_ifd, reg_addr, reg_val);
		mutex_unlock(&btfmslim->xfer_lock);
		if (ret) {
			BTFMSLIM_DBG("retrying to Write 0x%02x to reg 0x%x ret %d",
					 reg_val, reg_addr, ret);
		} else {
			BTFMSLIM_DBG("Written 0x%02x to reg 0x%x ret %d", reg_val, reg_addr, ret);
			break;
		}

		usleep_range(5000, 5100);
	}
	if (ret) {
		BTFMSLIM_DBG("retrying to Write 0x%02x to reg 0x%x ret %d",
				reg_val, reg_addr, ret);
	}
	return ret;
}

int btfm_slim_read(struct btfmslim *btfmslim, uint32_t reg, uint8_t pgd)
{
	int ret = -1;
	int slim_read_tries = SLIM_SLAVE_RW_MAX_TRIES;
	uint32_t reg_addr;
	BTFMSLIM_DBG("Read from %s", pgd?"PGD":"IFD");
	reg_addr = SLIM_SLAVE_REG_OFFSET + reg;

	for ( ; slim_read_tries != 0; slim_read_tries--) {
		mutex_lock(&btfmslim->xfer_lock);

		ret = slim_readb(pgd ? btfmslim->slim_pgd :
				&btfmslim->slim_ifd, reg_addr);
		BTFMSLIM_DBG("Read 0x%02x from reg 0x%x", ret, reg_addr);
		mutex_unlock(&btfmslim->xfer_lock);
		if (ret >= 0)
			break;
		usleep_range(5000, 5100);
	}

	return ret;
}

static int btfm_slim_hw_init_locked(struct btfmslim *btfmslim);

/* Return with io_lock held and the last port's reset interval elapsed. */
static void btfm_slim_lock_for_port_open(struct btfmslim *btfmslim)
{
	s64 remaining;

	for (;;) {
		mutex_lock(&btfmslim->io_lock);
		remaining = ktime_sub(btfmslim->port_open_after, ktime_get());
		if (remaining <= 0)
			return;
		mutex_unlock(&btfmslim->io_lock);

		/* Another port teardown may extend the deadline while we sleep. */
		msleep(DIV_ROUND_UP_ULL(remaining, NSEC_PER_MSEC));
	}
}

static void btfm_slim_record_last_port_close(struct btfmslim *btfmslim)
{
	lockdep_assert_held(&btfmslim->io_lock);

	if (btfmslim->num_streams)
		return;

	btfmslim->enabled = false;

	switch (btpower_get_chipset_version()) {
	case QCA_HSP_SOC_ID_0200:
	case QCA_HSP_SOC_ID_0210:
	case QCA_HSP_SOC_ID_1201:
	case QCA_HSP_SOC_ID_1211:
	case QCA_APACHE_SOC_ID_0100:
	case QCA_APACHE_SOC_ID_0110:
	case QCA_APACHE_SOC_ID_0120:
	case QCA_APACHE_SOC_ID_0121:
	case QCA_MOSELLE_SOC_ID_0100:
	case QCA_MOSELLE_SOC_ID_0110:
	case QCA_MOSELLE_SOC_ID_0120:
		/* Keep the bus reset interval before reinitializing or opening. */
		btfmslim->port_open_after =
			ktime_add_ms(ktime_get(), DELAY_FOR_PORT_OPEN_MS);
		break;
	}
}

static int btfm_slim_disable_ports(struct btfmslim *btfmslim,
				   const struct btfmslim_ch *ch, bool rxport,
				   unsigned int rate, unsigned int nchan)
{
	unsigned int i;
	int ret = 0;
	int err;

	if (!btfmslim->vendor_port_en)
		return 0;

	for (i = 0; i < nchan; i++) {
		err = btfmslim->vendor_port_en(btfmslim, &ch[i], rate,
					      rxport, false);
		if (err < 0) {
			BTFMSLIM_ERR("failed to disable port %u: %d",
				     ch[i].port, err);
			if (!ret)
				ret = err;
		}
	}

	return ret;
}

static int btfm_slim_unprepare_stream(struct slim_stream_runtime *stream,
				      bool rxport, unsigned int rate)
{
	bool disconnect_first = rxport && (rate == 44100 || rate == 88200);
	int ret = 0;
	int err;

	if (disconnect_first) {
		ret = slim_stream_unprepare_disconnect_port(stream, true, false);
		if (ret)
			BTFMSLIM_ERR("failed to disconnect SLIMbus ports: %d", ret);
	}

	err = slim_stream_disable(stream);
	if (err) {
		BTFMSLIM_ERR("failed to disable SLIMbus stream: %d", err);
		if (!ret)
			ret = err;
		if (!disconnect_first) {
			err = slim_stream_unprepare_disconnect_port(stream,
								    true, false);
			if (err)
				BTFMSLIM_ERR("failed to disconnect SLIMbus ports: %d",
					     err);
		}
	}

	err = slim_stream_unprepare_disconnect_port(stream, false, true);
	if (err)
		BTFMSLIM_ERR("failed to unprepare SLIMbus stream: %d", err);

	return ret ? ret : err;
}

static int btfm_slim_disable_ch_locked(struct btfmslim *btfmslim,
				      struct btfmslim_ch *ch, bool rxport,
				      unsigned int nchan)
{
	struct btfm_slim_codec_dai_data *dai = &ch->dai;
	int ret, err;

	lockdep_assert_held(&btfmslim->io_lock);

	if (!dai->sruntime) {
		if (!btfmslim->num_streams)
			btfmslim->enabled = false;
		return 0;
	}

	ret = btfm_slim_unprepare_stream(dai->sruntime, rxport,
					dai->sconfig.rate);
	err = btfm_slim_disable_ports(btfmslim, ch, rxport, dai->sconfig.rate,
				     nchan);
	slim_stream_free(dai->sruntime);
	dai->sruntime = NULL;
	kfree(dai->sconfig.chs);
	dai->sconfig.chs = NULL;

	btfmslim->num_streams--;
	btfm_slim_record_last_port_close(btfmslim);
	return ret ? ret : err;
}

int btfm_slim_enable_ch(struct btfmslim *btfmslim, struct btfmslim_ch *ch,
			bool rxport, unsigned int rate, unsigned int nchan)
{
	struct slim_stream_config *config = &ch->dai.sconfig;
	struct slim_stream_runtime *stream;
	unsigned int bps, i;
	int ret;

	for (;;) {
		btfm_slim_lock_for_port_open(btfmslim);
		bps = btfmslim->bps[ch->id];

		if (!ch->dai.sruntime)
			break;

		/* ALSA can prepare an already configured stream after an xrun. */
		if (config->rate == rate && config->bps == bps) {
			ret = 0;
			goto unlock;
		}

		ret = btfm_slim_disable_ch_locked(btfmslim, ch, rxport, nchan);
		mutex_unlock(&btfmslim->io_lock);
		if (ret)
			return ret;
	}

	/* The last stream may have shut down between startup and prepare. */
	ret = btfm_slim_hw_init_locked(btfmslim);
	if (ret)
		goto unlock;

	stream = slim_stream_allocate(btfmslim->slim_pgd, "BTFM_SLIM");
	if (IS_ERR_OR_NULL(stream)) {
		ret = stream ? PTR_ERR(stream) : -ENOMEM;
		goto unlock;
	}

	config->chs = kcalloc(nchan, sizeof(*config->chs), GFP_KERNEL);
	if (!config->chs) {
		ret = -ENOMEM;
		goto free_stream;
	}

	config->port_mask = 0;
	config->bps = bps;
	config->direction = rxport ? SNDRV_PCM_STREAM_PLAYBACK :
				     SNDRV_PCM_STREAM_CAPTURE;
	config->rate = rate;
	config->ch_count = nchan;

	for (i = 0; i < nchan; i++) {
		if (btfmslim->vendor_port_en) {
			ret = btfmslim->vendor_port_en(btfmslim, &ch[i], rate,
						      rxport, true);
			if (ret < 0) {
				BTFMSLIM_ERR("failed to enable port %u: %d",
					     ch[i].port, ret);
				/* Roll back this port in case the write reached it. */
				i++;
				goto disable_ports;
			}
		}
		config->chs[i] = ch[i].ch;
		config->port_mask |= BIT(ch[i].port);
	}

	if (btfm_feedback_ch_setting) {
		BTFMSLIM_DBG("port open for feedback ch, not setting PCM bit");
		btfm_feedback_ch_setting = 0;
	}

	ret = slim_stream_prepare(stream, config);
	if (ret) {
		BTFMSLIM_ERR("slim_stream_prepare failed: %d", ret);
		goto disable_ports;
	}

	ret = slim_stream_enable(stream);
	if (ret) {
		BTFMSLIM_ERR("slim_stream_enable failed: %d", ret);
		btfm_slim_unprepare_stream(stream, rxport, rate);
		goto disable_ports;
	}

	ch->dai.sruntime = stream;
	btfmslim->num_streams++;
	goto unlock;

disable_ports:
	btfm_slim_disable_ports(btfmslim, ch, rxport, rate, i);
	btfm_slim_record_last_port_close(btfmslim);
	kfree(config->chs);
	config->chs = NULL;
free_stream:
	slim_stream_free(stream);
unlock:
	mutex_unlock(&btfmslim->io_lock);
	return ret;
}

int btfm_slim_disable_ch(struct btfmslim *btfmslim, struct btfmslim_ch *ch,
			bool rxport, unsigned int nchan)
{
	int ret;

	mutex_lock(&btfmslim->io_lock);
	ret = btfm_slim_disable_ch_locked(btfmslim, ch, rxport, nchan);
	mutex_unlock(&btfmslim->io_lock);

	return ret;
}

static int btfm_slim_alloc_port(struct btfmslim *btfmslim)
{
	int ret = -EINVAL, i;
	int  chipset_ver;
	struct btfmslim_ch *rx_chs;
	struct btfmslim_ch *tx_chs;

	if (!btfmslim)
		return ret;

	chipset_ver = btpower_get_chipset_version();
	BTFMSLIM_INFO("chipset soc version:%x", chipset_ver);

	rx_chs = btfmslim->rx_chs;
	tx_chs = btfmslim->tx_chs;
	if ((chipset_ver >=  QCA_CHEROKEE_SOC_ID_0310) &&
		(chipset_ver <=  QCA_CHEROKEE_SOC_ID_0320_UMC)) {
		for (i = 0; (tx_chs->port != BTFM_SLIM_PGD_PORT_LAST) &&
		(i < BTFM_SLIM_NUM_CODEC_DAIS); i++, tx_chs++) {
			if (tx_chs->port == SLAVE_SB_PGD_PORT_TX1_FM)
				tx_chs->port = CHRKVER3_SB_PGD_PORT_TX1_FM;
			else if (tx_chs->port == SLAVE_SB_PGD_PORT_TX2_FM)
				tx_chs->port = CHRKVER3_SB_PGD_PORT_TX2_FM;
			BTFMSLIM_INFO("Tx port:%d", tx_chs->port);
		}
		tx_chs = btfmslim->tx_chs;
	}
	if (!rx_chs || !tx_chs)
		return ret;

	return 0;
}

static int btfm_slim_get_logical_addr(struct slim_device *slim)
{
	int ret = 0;
	const unsigned long timeout = jiffies +
			      msecs_to_jiffies(SLIM_SLAVE_PRESENT_TIMEOUT);
	BTFMSLIM_INFO("");

	do {

		ret = slim_get_logical_addr(slim);
		if (!ret)  {
			BTFMSLIM_DBG("Assigned l-addr: 0x%x", slim->laddr);
			break;
		}
		/* Give SLIMBUS time to report present and be ready. */
		usleep_range(1000, 1100);
		BTFMSLIM_DBG("retyring get logical addr");
	} while (time_before(jiffies, timeout));

	return ret;
}

static int btfm_slim_hw_init_locked(struct btfmslim *btfmslim)
{
	int ret;
	int chipset_ver;
	struct slim_device *slim;
	struct slim_device *slim_ifd;

	lockdep_assert_held(&btfmslim->io_lock);

	if (btfmslim->enabled) {
		BTFMSLIM_DBG("Already enabled");
		return 0;
	}

	slim = btfmslim->slim_pgd;
	slim_ifd = &btfmslim->slim_ifd;

	BTFMSLIM_INFO(
		"PGD Enum Addr: mfr id:%.02x prod code:%.02x dev ind:%.02x ins:%.02x",
		slim->e_addr.manf_id, slim->e_addr.prod_code,
		slim->e_addr.dev_index, slim->e_addr.instance);


	chipset_ver = btpower_get_chipset_version();
	BTFMSLIM_INFO("chipset soc version:%x", chipset_ver);

	if (chipset_ver == QCA_HSP_SOC_ID_0100 ||
		chipset_ver == QCA_HSP_SOC_ID_0110 ||
		chipset_ver == QCA_HSP_SOC_ID_0200 ||
		chipset_ver == QCA_HSP_SOC_ID_0210 ||
		chipset_ver == QCA_HSP_SOC_ID_1201 ||
		chipset_ver == QCA_HSP_SOC_ID_1211) {
		BTFMSLIM_INFO("chipset is hastings prime, overwriting EA");
		slim->is_laddr_valid = false;
		slim->e_addr.manf_id = SLIM_MANF_ID_QCOM;
		slim->e_addr.prod_code = SLIM_PROD_CODE;
		slim->e_addr.dev_index = 0x01;
		slim->e_addr.instance = 0x0;
		/* we are doing this to indicate that this is not a child node
		 * (doesn't have call back functions). Needed only for querying
		 * logical address.
		 */
		slim_ifd->dev.driver = NULL;
		slim_ifd->ctrl = btfmslim->slim_pgd->ctrl; //slimbus controller structure.
		slim_ifd->is_laddr_valid = false;
		slim_ifd->e_addr.manf_id = SLIM_MANF_ID_QCOM;
		slim_ifd->e_addr.prod_code = SLIM_PROD_CODE;
		slim_ifd->e_addr.dev_index = 0x0;
		slim_ifd->e_addr.instance = 0x0;
		slim_ifd->laddr = 0x0;
	} else if (chipset_ver == QCA_MOSELLE_SOC_ID_0100 ||
		chipset_ver == QCA_MOSELLE_SOC_ID_0110 ||
		chipset_ver == QCA_MOSELLE_SOC_ID_0120) {
		BTFMSLIM_INFO("chipset is Moselle, overwriting EA");
		slim->is_laddr_valid = false;
		slim->e_addr.manf_id = SLIM_MANF_ID_QCOM;
		slim->e_addr.prod_code = 0x222;
		slim->e_addr.dev_index = 0x01;
		slim->e_addr.instance = 0x0;
		/* we are doing this to indicate that this is not a child node
		 * (doesn't have call back functions). Needed only for querying
		 * logical address.
		 */
		slim_ifd->dev.driver = NULL;
		slim_ifd->ctrl = btfmslim->slim_pgd->ctrl; //slimbus controller structure.
		slim_ifd->is_laddr_valid = false;
		slim_ifd->e_addr.manf_id = SLIM_MANF_ID_QCOM;
		slim_ifd->e_addr.prod_code = 0x222;
		slim_ifd->e_addr.dev_index = 0x0;
		slim_ifd->e_addr.instance = 0x0;
		slim_ifd->laddr = 0x0;
	} else if (chipset_ver == QCA_HAMILTON_SOC_ID_0100 ||
		chipset_ver ==  QCA_HAMILTON_SOC_ID_0101 ||
		chipset_ver ==  QCA_HAMILTON_SOC_ID_0200) {
		BTFMSLIM_INFO("chipset is Hamliton, overwriting EA");
		slim->is_laddr_valid = false;
		slim->e_addr.manf_id = SLIM_MANF_ID_QCOM;
		slim->e_addr.prod_code = 0x220;
		slim->e_addr.dev_index = 0x01;
		slim->e_addr.instance = 0x0;
		/* we are doing this to indicate that this is not a child node
		 * (doesn't have call back functions). Needed only for querying
		 * logical address.
		 */
		slim_ifd->dev.driver = NULL;
		slim_ifd->ctrl = btfmslim->slim_pgd->ctrl; //slimbus controller structure.
		slim_ifd->is_laddr_valid = false;
		slim_ifd->e_addr.manf_id = SLIM_MANF_ID_QCOM;
		slim_ifd->e_addr.prod_code = 0x220;
		slim_ifd->e_addr.dev_index = 0x0;
		slim_ifd->e_addr.instance = 0x0;
		slim_ifd->laddr = 0x0;
	} else if (chipset_ver == QCA_CHEROKEE_SOC_ID_0200 ||
		chipset_ver ==  QCA_CHEROKEE_SOC_ID_0201  ||
		chipset_ver ==  QCA_CHEROKEE_SOC_ID_0210  ||
		chipset_ver ==  QCA_CHEROKEE_SOC_ID_0211  ||
		chipset_ver ==  QCA_CHEROKEE_SOC_ID_0310  ||
		chipset_ver ==  QCA_CHEROKEE_SOC_ID_0320  ||
		chipset_ver ==  QCA_CHEROKEE_SOC_ID_0320_UMC  ||
		chipset_ver ==  QCA_APACHE_SOC_ID_0100  ||
		chipset_ver ==  QCA_APACHE_SOC_ID_0110  ||
		chipset_ver ==  QCA_APACHE_SOC_ID_0120 ||
		chipset_ver ==  QCA_APACHE_SOC_ID_0121 ||
		chipset_ver ==  QCA_COMANCHE_SOC_ID_0101 ||
		chipset_ver ==  QCA_COMANCHE_SOC_ID_0110 ||
		chipset_ver ==  QCA_COMANCHE_SOC_ID_0120 ||
		chipset_ver ==  QCA_COMANCHE_SOC_ID_0130 ||
		chipset_ver ==  QCA_COMANCHE_SOC_ID_4130 ||
		chipset_ver ==  QCA_COMANCHE_SOC_ID_5120 ||
		chipset_ver ==  QCA_COMANCHE_SOC_ID_5130) {
		BTFMSLIM_INFO("chipset is Chk/Apache/CMC, overwriting EA");
		slim->is_laddr_valid = false;
		slim->e_addr.manf_id = SLIM_MANF_ID_QCOM;
		slim->e_addr.prod_code = 0x220;
		slim->e_addr.dev_index = 0x01;
		slim->e_addr.instance = 0x0;
		/* we are doing this to indicate that this is not a child node
		 * (doesn't have call back functions). Needed only for querying
		 * logical address.
		 */
		slim_ifd->dev.driver = NULL;
		slim_ifd->ctrl = btfmslim->slim_pgd->ctrl; //slimbus controller structure.
		slim_ifd->is_laddr_valid = false;
		slim_ifd->e_addr.manf_id = SLIM_MANF_ID_QCOM;
		slim_ifd->e_addr.prod_code = 0x220;
		slim_ifd->e_addr.dev_index = 0x0;
		slim_ifd->e_addr.instance = 0x0;
		slim_ifd->laddr = 0x0;
	}
	BTFMSLIM_INFO(
		"PGD Enum Addr: manu id:%.02x prod code:%.02x dev idx:%.02x instance:%.02x",
		slim->e_addr.manf_id, slim->e_addr.prod_code,
		slim->e_addr.dev_index, slim->e_addr.instance);

	BTFMSLIM_INFO(
		"IFD Enum Addr: manu id:%.02x prod code:%.02x dev idx:%.02x instance:%.02x",
		slim_ifd->e_addr.manf_id, slim_ifd->e_addr.prod_code,
		slim_ifd->e_addr.dev_index, slim_ifd->e_addr.instance);

	/* Assign Logical Address for PGD (Ported Generic Device)
	 * enumeration address
	 */
	ret = btfm_slim_get_logical_addr(btfmslim->slim_pgd);
	if (ret) {
		BTFMSLIM_ERR("failed to get slimbus logical address: %d", ret);
		goto error;
	}

	/* Assign Logical Address for Ported Generic Device
	 * enumeration address
	 */
	ret = btfm_slim_get_logical_addr(&btfmslim->slim_ifd);
	if (ret) {
		BTFMSLIM_ERR("failed to get slimbus logical address: %d", ret);
		goto error;
	}

	ret = btfm_slim_alloc_port(btfmslim);
	if (ret != 0)
		goto error;
	/* Start vendor specific initialization and get port information */
	if (btfmslim->vendor_init)
		ret = btfmslim->vendor_init(btfmslim);

	btfmslim->enabled = !ret;
error:
	return ret;
}

int btfm_slim_hw_startup(struct btfmslim *btfmslim)
{
	int ret = 0;

	if (!btfmslim)
		return -EINVAL;

	mutex_lock(&btfmslim->io_lock);
	/* Prepare will wait for a pending reset before accessing the bus. */
	if (!ktime_before(ktime_get(), btfmslim->port_open_after))
		ret = btfm_slim_hw_init_locked(btfmslim);
	mutex_unlock(&btfmslim->io_lock);

	return ret;
}

int btfm_slim_hw_init(struct btfmslim *btfmslim)
{
	int ret;

	if (!btfmslim)
		return -EINVAL;

	btfm_slim_lock_for_port_open(btfmslim);
	ret = btfm_slim_hw_init_locked(btfmslim);
	mutex_unlock(&btfmslim->io_lock);

	return ret;
}

static int btfm_slim_status(struct slim_device *sdev,
				enum slim_device_status status)
{
	struct device *dev = &sdev->dev;
	struct btfmslim *btfm_slim;
	int ret = 0;
	btfm_slim = dev_get_drvdata(dev);
	ret = btfm_slim_register_codec(btfm_slim);
	if (ret)
		BTFMSLIM_ERR("error, registering slimbus codec failed");

	return ret;
}

static long btfm_slim_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	int ret = 0;

	switch (cmd) {
	case BT_CMD_SLIM_TEST:
		BTFMSLIM_INFO("cmd BT_CMD_SLIM_TEST, call btfm_slim_hw_init");
		ret = btfm_slim_hw_init(btfm_slim_drv_data);
		break;
	}
	return ret;
}

static const struct file_operations bt_dev_fops = {
	.unlocked_ioctl = btfm_slim_ioctl,
	.compat_ioctl = btfm_slim_ioctl,
};

static int btfm_slim_probe(struct slim_device *slim)
{
	int ret = 0;
	struct btfmslim *btfm_slim;

	pr_info("%s: name = %s\n", __func__, dev_name(&slim->dev));
	/*this as true during the probe then slimbus won't check for logical address*/
	slim->is_laddr_valid = true;
	dev_set_name(&slim->dev, "%s", "btfmslim_slave");
	pr_info("%s: name = %s\n", __func__, dev_name(&slim->dev));

	BTFMSLIM_DBG("");
	BTFMSLIM_ERR("is_laddr_valid is true");
	if (!slim->ctrl)
		return -EINVAL;

	/* Allocation btfmslim data pointer */
	btfm_slim = kzalloc(sizeof(struct btfmslim), GFP_KERNEL);
	if (btfm_slim == NULL) {
		BTFMSLIM_ERR("error, allocation failed");
		return -ENOMEM;
	}
	/* BTFM Slimbus driver control data configuration */
	btfm_slim->slim_pgd = slim;
	/* Assign vendor specific function */
	btfm_slim->rx_chs = SLIM_SLAVE_RXPORT;
	btfm_slim->tx_chs = SLIM_SLAVE_TXPORT;
	btfm_slim->vendor_init = SLIM_SLAVE_INIT;
	btfm_slim->vendor_port_en = SLIM_SLAVE_PORT_EN;

	/* Created Mutex for slimbus data transfer */
	mutex_init(&btfm_slim->io_lock);
	mutex_init(&btfm_slim->xfer_lock);
	dev_set_drvdata(&slim->dev, btfm_slim);

	/* Driver specific data allocation */
	btfm_slim->dev = &slim->dev;
	ret = btpower_register_slimdev(&slim->dev);
	if (ret < 0) {
		btfm_slim_unregister_codec(&slim->dev);
		ret = -EPROBE_DEFER;
		goto dealloc;
	}

	btfm_slim_drv_data = btfm_slim;
	btfm_slim_major = register_chrdev(0, "btfm_slim", &bt_dev_fops);
	if (btfm_slim_major < 0) {
		BTFMSLIM_ERR("%s: failed to allocate char dev\n", __func__);
		ret = -1;
		goto register_err;
	}

	btfm_slim_class = class_create(THIS_MODULE, "btfmslim-dev");
	if (IS_ERR(btfm_slim_class)) {
		BTFMSLIM_ERR("%s: coudn't create class\n", __func__);
		ret = -1;
		goto class_err;
	}

	if (device_create(btfm_slim_class, NULL, MKDEV(btfm_slim_major, 0),
		NULL, "btfmslim") == NULL) {
		BTFMSLIM_ERR("%s: failed to allocate char dev\n", __func__);
		ret = -1;
		goto device_err;
	}
	return ret;

device_err:
	class_destroy(btfm_slim_class);
class_err:
	unregister_chrdev(btfm_slim_major, "btfm_slim");
register_err:
	btfm_slim_unregister_codec(&slim->dev);
dealloc:
	mutex_destroy(&btfm_slim->io_lock);
	mutex_destroy(&btfm_slim->xfer_lock);
	kfree(btfm_slim);
	return ret;
}

static void btfm_slim_remove(struct slim_device *slim)
{
	struct device *dev = &slim->dev;
	struct btfmslim *btfm_slim = dev_get_drvdata(dev);
	BTFMSLIM_DBG("");
	snd_soc_unregister_component(&slim->dev);
	mutex_destroy(&btfm_slim->io_lock);
	mutex_destroy(&btfm_slim->xfer_lock);
	kfree(btfm_slim);
}

static const struct slim_device_id btfm_slim_id[] = {
	{
	.manf_id = SLIM_MANF_ID_QCOM,
	.prod_code = SLIM_PROD_CODE,
	.dev_index = 0x1,
	.instance = 0x0,
	},
	{
	.manf_id = SLIM_MANF_ID_QCOM,
	.prod_code = 0x220,
	.dev_index = 0x1,
	.instance = 0x0,
	}
};

MODULE_DEVICE_TABLE(slim, btfm_slim_id);

static struct slim_driver btfm_slim_driver = {
	.driver = {
		.name = "btfmslim-driver",
		.owner = THIS_MODULE,
	},
	.probe = btfm_slim_probe,
	.device_status = btfm_slim_status,
	.remove = btfm_slim_remove,
	.id_table = btfm_slim_id
};

module_slim_driver(btfm_slim_driver);
MODULE_LICENSE("GPL v2");
MODULE_DESCRIPTION("BTFM Slimbus Slave driver");
