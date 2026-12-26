// SPDX-License-Identifier: GPL-2.0
/*
 * Light and proximity sensor of the Samsung Galaxy J5 (2017): ams TMD3725.
 *
 * Read on demand (IIO): the first reading powers the chip, two seconds
 * without one switch it off with its infrared LED. Registers, timings and the
 * lux formula are those of Samsung's driver for this phone (drivers/sensors/
 * tmd3725.c, GPL-2.0, Samsung Electronics).
 */

#include <linux/delay.h>
#include <linux/i2c.h>
#include <linux/iio/iio.h>
#include <linux/iopoll.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/pm_runtime.h>
#include <linux/regulator/consumer.h>

#define TMD_ENABLE		0x80
#define  TMD_PON		BIT(0)
#define  TMD_AEN		BIT(1)
#define  TMD_PEN		BIT(2)
#define  TMD_WEN		BIT(3)
#define TMD_ATIME		0x81
#define TMD_PRATE		0x82
#define TMD_WTIME		0x83
#define TMD_PPERS		0x8c
#define TMD_PGCFG0		0x8e
#define TMD_PGCFG1		0x8f
#define TMD_CFG1		0x90	/* light gain: 0 1x, 1 4x, 2 16x */
#define TMD_ID			0x92
#define  TMD_ID_3725		0xe4
#define TMD_CLEAR		0x94	/* then red, green, blue: 16 bit each */
#define TMD_PDATA		0x9c
#define TMD_CFG3		0xab
#define TMD_POFFSET_L		0xc0
#define TMD_POFFSET_H		0xc1
#define TMD_AZ_CONFIG		0xd6
#define TMD_CALIB		0xd7
#define TMD_CALIBCFG		0xd9
#define  TMD_CALIB_AUTO		BIT(3)
#define  TMD_CALIB_TARGET	(7 << 5)
#define TMD_CALIBSTAT		0xdc
#define TMD_INTENAB		0xdd

#define TMD_ATIME_SET		0x11	/* 18 steps of 2.8 ms */
#define TMD_LIGHT_MS		60
#define TMD_COVERED		100	/* so much above the best offset: something is on it */
#define TMD_LUX_MAX		150000

struct tmd3725 {
	struct i2c_client *client;
	struct regulator_bulk_data supplies[2];
	struct mutex lock;	/* one reading at a time: the gain may change */
	int gain;		/* TMD_CFG1 */
	int best;		/* smallest offset measured: nothing near */
	int lux;
};

static const struct iio_chan_spec tmd3725_channels[] = {
	{
		.type = IIO_LIGHT,
		.info_mask_separate = BIT(IIO_CHAN_INFO_PROCESSED),
	}, {
		.type = IIO_PROXIMITY,
		.info_mask_separate = BIT(IIO_CHAN_INFO_RAW),
	},
};

static const struct {
	u8 reg, val;
} tmd3725_setup[] = {
	{ TMD_CFG3, 0x80 },		/* reading the status clears it */
	{ TMD_AZ_CONFIG, 0x7f },	/* light: zeroed once */
	{ TMD_ATIME, TMD_ATIME_SET },
	{ TMD_PPERS, 0x30 },
	{ TMD_PGCFG0, 0x96 },		/* 23 pulses of 16 us */
	{ TMD_PGCFG1, 0x08 },		/* 54 mA */
	{ TMD_PRATE, 0x38 },		/* every 5 ms */
	{ TMD_WTIME, 0x00 },
	{ TMD_INTENAB, 0x00 },
	{ TMD_CALIBCFG, TMD_CALIB_AUTO | 3 << 5 },
	{ TMD_ENABLE, TMD_PON },
};

/*
 * Measures what comes back with nothing near (the glass) and takes it off.
 * Switched on already at the ear, that would hide the ear itself: then the
 * best offset known is kept.
 */
static int tmd3725_calibrate(struct tmd3725 *tmd)
{
	struct i2c_client *client = tmd->client;
	int ret, stat, offset;

	ret = i2c_smbus_write_byte_data(client, TMD_CALIB, 1);
	if (ret)
		return ret;

	ret = read_poll_timeout(i2c_smbus_read_byte_data, stat,
				stat < 0 || stat & 1, 2000, 200000, false,
				client, TMD_CALIBSTAT);
	if (stat < 0)
		return stat;
	if (ret)
		return ret;
	i2c_smbus_write_byte_data(client, TMD_CALIBSTAT, 1);

	offset = i2c_smbus_read_byte_data(client, TMD_POFFSET_L);
	if (offset < 0)
		return offset;
	ret = i2c_smbus_read_byte_data(client, TMD_POFFSET_H);
	if (ret < 0)
		return ret;
	if (ret)	/* the sign: less than nothing comes back */
		offset = 0;

	if (offset <= tmd->best + TMD_COVERED) {
		tmd->best = min(tmd->best, offset);
		return 0;
	}
	ret = i2c_smbus_write_byte_data(client, TMD_POFFSET_L, tmd->best);
	if (ret)
		return ret;
	return i2c_smbus_write_byte_data(client, TMD_POFFSET_H, 0);
}

static int tmd3725_resume(struct device *dev)
{
	struct tmd3725 *tmd = iio_priv(dev_get_drvdata(dev));
	int i, ret;

	ret = regulator_bulk_enable(ARRAY_SIZE(tmd->supplies), tmd->supplies);
	if (ret)
		return ret;
	usleep_range(10000, 12000);

	for (i = 0; i < ARRAY_SIZE(tmd3725_setup); i++) {
		ret = i2c_smbus_write_byte_data(tmd->client, tmd3725_setup[i].reg,
						tmd3725_setup[i].val);
		if (ret)
			goto off;
	}
	ret = i2c_smbus_write_byte_data(tmd->client, TMD_CFG1, tmd->gain);
	if (ret)
		goto off;
	ret = tmd3725_calibrate(tmd);
	if (ret)
		dev_warn(dev, "proximity not calibrated: %d\n", ret);
	ret = i2c_smbus_write_byte_data(tmd->client, TMD_ENABLE,
					TMD_PON | TMD_AEN | TMD_PEN | TMD_WEN);
	if (ret)
		goto off;
	msleep(TMD_LIGHT_MS + 10);
	return 0;

off:
	regulator_bulk_disable(ARRAY_SIZE(tmd->supplies), tmd->supplies);
	return ret;
}

static int tmd3725_suspend(struct device *dev)
{
	struct tmd3725 *tmd = iio_priv(dev_get_drvdata(dev));

	i2c_smbus_write_byte_data(tmd->client, TMD_ENABLE, 0);
	return regulator_bulk_disable(ARRAY_SIZE(tmd->supplies), tmd->supplies);
}

static DEFINE_RUNTIME_DEV_PM_OPS(tmd3725_pm, tmd3725_suspend, tmd3725_resume, NULL);

static int tmd3725_lux(struct tmd3725 *tmd)
{
	static const int times[] = { 1, 4, 16 };
	s64 lux;
	int c[4], i, tries, gain;

	for (tries = 0; tries < 2; tries++) {
		for (i = 0; i < 4; i++) {
			c[i] = i2c_smbus_read_word_data(tmd->client, TMD_CLEAR + 2 * i);
			if (c[i] < 0)
				return c[i];
		}
		if (tmd->gain == 0 && c[0] < 25)
			gain = 2;
		else if (tmd->gain == 2 && c[0] > 15000)
			gain = 0;
		else
			break;
		/* too dark or too bright for this gain: once more with the other */
		i = i2c_smbus_write_byte_data(tmd->client, TMD_CFG1, gain);
		if (i)
			return i;
		tmd->gain = gain;
		msleep(2 * TMD_LIGHT_MS);
	}
	if (tmd->gain == 0 && c[0] >= 18500)
		return TMD_LUX_MAX;

	/* the clear channel sees infrared too: the colours take it off */
	lux = (s64)c[0] * 1000 - (s64)c[1] * 830 + (s64)c[2] * 1100 - (s64)c[3] * 1180;
	lux = max(lux, 0) / 1000 * 925 * 10;
	lux = div_s64(lux, (TMD_ATIME_SET + 1) * 28 * times[tmd->gain]);
	return min(lux, TMD_LUX_MAX);
}

static int tmd3725_read_raw(struct iio_dev *iio, struct iio_chan_spec const *chan,
			    int *val, int *val2, long mask)
{
	struct tmd3725 *tmd = iio_priv(iio);
	struct device *dev = &tmd->client->dev;
	int ret;

	ret = pm_runtime_resume_and_get(dev);
	if (ret)
		return ret;
	mutex_lock(&tmd->lock);
	if (chan->type == IIO_PROXIMITY)
		ret = i2c_smbus_read_byte_data(tmd->client, TMD_PDATA);
	else
		ret = tmd3725_lux(tmd);
	mutex_unlock(&tmd->lock);
	pm_runtime_put_autosuspend(dev);
	if (ret < 0)
		return ret;
	*val = ret;
	return IIO_VAL_INT;
}

static const struct iio_info tmd3725_info = {
	.read_raw = tmd3725_read_raw,
};

static int tmd3725_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct iio_dev *iio;
	struct tmd3725 *tmd;
	int ret;

	iio = devm_iio_device_alloc(dev, sizeof(*tmd));
	if (!iio)
		return -ENOMEM;
	tmd = iio_priv(iio);
	tmd->client = client;
	tmd->gain = 2;
	tmd->best = 150;	/* until a first measure: a usual one is below */
	i2c_set_clientdata(client, iio);

	ret = devm_mutex_init(dev, &tmd->lock);
	if (ret)
		return ret;

	tmd->supplies[0].supply = "vdd";
	tmd->supplies[1].supply = "vled";
	ret = devm_regulator_bulk_get(dev, ARRAY_SIZE(tmd->supplies), tmd->supplies);
	if (ret)
		return dev_err_probe(dev, ret, "no power supplies\n");

	ret = regulator_bulk_enable(ARRAY_SIZE(tmd->supplies), tmd->supplies);
	if (ret)
		return ret;
	usleep_range(10000, 12000);
	ret = i2c_smbus_read_byte_data(client, TMD_ID);
	regulator_bulk_disable(ARRAY_SIZE(tmd->supplies), tmd->supplies);
	if (ret < 0)
		return dev_err_probe(dev, ret, "no answer\n");
	if (ret != TMD_ID_3725)
		return dev_err_probe(dev, -ENODEV, "not a TMD3725: 0x%02x\n", ret);

	pm_runtime_set_autosuspend_delay(dev, 2000);
	pm_runtime_use_autosuspend(dev);
	ret = devm_pm_runtime_enable(dev);
	if (ret)
		return ret;

	iio->name = "tmd3725";
	iio->channels = tmd3725_channels;
	iio->num_channels = ARRAY_SIZE(tmd3725_channels);
	iio->info = &tmd3725_info;
	iio->modes = INDIO_DIRECT_MODE;
	return devm_iio_device_register(dev, iio);
}

static const struct of_device_id tmd3725_of_match[] = {
	{ .compatible = "ams,tmd3725" },
	{ }
};
MODULE_DEVICE_TABLE(of, tmd3725_of_match);

static const struct i2c_device_id tmd3725_id[] = {
	{ .name = "tmd3725" },
	{ }
};
MODULE_DEVICE_TABLE(i2c, tmd3725_id);

static struct i2c_driver tmd3725_driver = {
	.driver = {
		.name = "tmd3725-j5y17",
		.of_match_table = tmd3725_of_match,
		.pm = pm_ptr(&tmd3725_pm),
	},
	.probe = tmd3725_probe,
	.id_table = tmd3725_id,
};
module_i2c_driver(tmd3725_driver);

MODULE_DESCRIPTION("ams TMD3725 light and proximity sensor");
MODULE_LICENSE("GPL");
