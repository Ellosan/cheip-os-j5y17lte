// SPDX-License-Identifier: GPL-2.0-only
/*
 * Battery charging for the Samsung Galaxy J5 (2017): S2MU005 charger with the
 * battery thermistor on the SoC's ADC.
 *
 * The rules are those of the stock system (battery nodes of Samsung's GPL
 * device tree, battery_v2/s2mu005_charger.c), with lower currents:
 *
 *   battery       charging
 *   <= 0 C        off, until 5 C
 *   <= 15 C       900 mA up to 4.15 V, until 20 C
 *   normal        by cable, up to 4.35 V
 *   >= 41 C       900 mA up to 4.15 V, until 39 C
 *   >= 50 C       off, until 45 C
 *   unreadable    off
 *
 * While it charges, the chip's own 80 s watchdog runs and only a completed
 * check of the battery restarts it: if this driver or the kernel hangs, the
 * chip stops charging by itself.
 *
 * No USB host mode: it would put 5 V on the port, and nothing switches the
 * controller's role yet.
 */

#include <linux/bitfield.h>
#include <linux/delay.h>
#include <linux/iio/consumer.h>
#include <linux/interrupt.h>
#include <linux/mfd/samsung/core.h>
#include <linux/mfd/samsung/s2mu005.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pm_wakeup.h>
#include <linux/power_supply.h>
#include <linux/regmap.h>
#include <linux/sort.h>
#include <linux/workqueue.h>

/* Bits the common header does not have, or has at other places than Samsung */
#define SC_MODE_OFF		0
#define SC_MODE_BUCK		1	/* the phone from the cable, no charging */
#define SC_MODE_CHARGE		2
#define SC_CTRL12_MIVR		BIT(7)
#define SC_CTRL12_WDT		GENMASK(1, 0)
#define SC_CTRL12_WDT_OFF	1
#define SC_CTRL12_WDT_ON	2
#define SC_CTRL13_WDT_CLEAR	BIT(0)
#define SC_VIN_DROP_4V5		3
#define SC_CTRL18_TIMERS	GENMASK(5, 0)
#define SC_CTRL18_90MIN_80S	0x35	/* top-off timer, watchdog */

#define SC_POLL_CABLE_MS	10000
#define SC_POLL_DETECT_MS	1000
#define SC_POLL_IDLE_MS		30000

#define SC_BATTERY_MAX_UV	4400000

enum sc_zone { SC_OFF, SC_REDUCED, SC_NORMAL };

struct sc_limits {
	int input_ma;
	int charge_ma;
	int float_mv;
	int recharge_uv;
};

struct sc {
	struct device *dev;
	struct regmap *regmap;
	struct iio_channel *temp_adc;
	struct power_supply *psy;
	struct delayed_work work;
	struct mutex lock;	/* the chip's settings and the fields below */
	unsigned int rev;
	bool online;
	bool charging;
	bool hot, cold, warm, cool;
	bool temp_ok;
	int temp;		/* 0.1 C */
	int usb_type;
	int status;
	int detect_tries;
	struct sc_limits lim;
};

/* Thermistor: 12-bit ADC value to 0.1 C, from the stock device tree */
static const struct { int adc, temp; } sc_temp_table[] = {
	{  330, 900 }, {  366, 850 }, {  383, 830 }, {  421, 800 },
	{  496, 750 }, {  570, 700 }, {  668, 650 }, {  781, 600 },
	{  861, 570 }, {  900, 550 }, {  994, 520 }, { 1056, 500 },
	{ 1152, 470 }, { 1220, 450 }, { 1405, 400 }, { 1609, 350 },
	{ 1820, 300 }, { 2028, 250 }, { 2246, 200 }, { 2444, 150 },
	{ 2652, 100 }, { 2818,  70 }, { 2914,  50 }, { 2977,  30 },
	{ 3040,  20 }, { 3117,   0 }, { 3152, -10 }, { 3213, -30 },
	{ 3279, -50 }, { 3416, -100 }, { 3531, -150 }, { 3630, -200 },
};

static int sc_cmp_int(const void *a, const void *b)
{
	return *(const int *)a - *(const int *)b;
}

static int sc_read_temp(struct sc *sc, int *temp)
{
	const int last = ARRAY_SIZE(sc_temp_table) - 1;
	int v[5], adc, i, ret;

	for (i = 0; i < ARRAY_SIZE(v); i++) {
		ret = iio_read_channel_raw(sc->temp_adc, &v[i]);
		if (ret < 0)
			return ret;
	}
	sort(v, ARRAY_SIZE(v), sizeof(v[0]), sc_cmp_int, NULL);
	adc = (v[1] + v[2] + v[3]) / 3;

	/* Outside the table: no battery, a broken contact, or beyond 90 C */
	if (adc < sc_temp_table[0].adc || adc > sc_temp_table[last].adc) {
		dev_warn_ratelimited(sc->dev, "battery thermistor reads %d\n", adc);
		return -ERANGE;
	}

	for (i = 1; i < last; i++)
		if (adc <= sc_temp_table[i].adc)
			break;
	*temp = sc_temp_table[i].temp +
		(sc_temp_table[i - 1].temp - sc_temp_table[i].temp) *
		(sc_temp_table[i].adc - adc) /
		(sc_temp_table[i].adc - sc_temp_table[i - 1].adc);

	return 0;
}

static enum sc_zone sc_update_zone(struct sc *sc)
{
	int t;

	sc->temp_ok = !sc_read_temp(sc, &sc->temp);
	if (!sc->temp_ok)
		return SC_OFF;

	t = sc->temp;
	sc->hot = t >= 500 || (sc->hot && t > 450);
	sc->cold = t <= 0 || (sc->cold && t < 50);
	sc->warm = t >= 410 || (sc->warm && t > 390);
	sc->cool = t <= 150 || (sc->cool && t < 200);

	if (sc->hot || sc->cold)
		return SC_OFF;
	return sc->warm || sc->cool ? SC_REDUCED : SC_NORMAL;
}

/* The fuel gauge's voltage; an error while its driver is not there */
static int sc_battery_uv(int *uv)
{
	struct power_supply *fg = power_supply_get_by_name("s2mu005-fuel-gauge");
	union power_supply_propval val;
	int ret;

	if (!fg)
		return -ENODEV;
	ret = power_supply_get_property(fg, POWER_SUPPLY_PROP_VOLTAGE_NOW, &val);
	power_supply_put(fg);
	if (!ret)
		*uv = val.intval;
	return ret;
}

static int sc_set_mode(struct sc *sc, unsigned int mode)
{
	return regmap_update_bits(sc->regmap, S2MU005_REG_CHGR_CTRL0,
				  S2MU005_CHGR_OP_MODE | S2MU005_CHGR_CHG_EN,
				  mode | S2MU005_CHGR_CHG_EN);
}

static int sc_stop(struct sc *sc)
{
	int ret;

	/* Chips before revision 4 have no mode that only feeds the phone */
	ret = sc_set_mode(sc, sc->rev >= 4 ? SC_MODE_BUCK : SC_MODE_OFF);
	if (ret)
		return ret;
	sc->charging = false;

	return regmap_update_bits(sc->regmap, S2MU005_REG_CHGR_CTRL12,
				  SC_CTRL12_WDT, SC_CTRL12_WDT_OFF);
}

static int sc_set_checked(struct sc *sc, unsigned int reg, unsigned int mask,
			  unsigned int val)
{
	unsigned int got;
	int ret;

	ret = regmap_update_bits(sc->regmap, reg, mask, val);
	if (!ret)
		ret = regmap_read(sc->regmap, reg, &got);
	if (!ret && (got & mask) != val)
		ret = -EIO;
	return ret;
}

/* Each limit is read back: a chip that did not take one does not charge */
static int sc_set_limits(struct sc *sc, const struct sc_limits *l)
{
	unsigned int fast = (l->charge_ma - 100) / 50 + 1;
	int ret;

	ret = sc_set_checked(sc, S2MU005_REG_CHGR_CTRL8, S2MU005_CHGR_VF_VBAT,
			     FIELD_PREP(S2MU005_CHGR_VF_VBAT,
					(l->float_mv - 3900) / 10));
	if (!ret)
		ret = sc_set_checked(sc, S2MU005_REG_CHGR_CTRL2,
				     S2MU005_CHGR_IN_CURR_LIM,
				     (l->input_ma - 100) / 50);
	if (!ret)
		ret = sc_set_checked(sc, S2MU005_REG_CHGR_CTRL7,
				     S2MU005_CHGR_FAST_CHG_CURR, fast);
	/* The current near an empty battery: Samsung stops at 1 A */
	if (!ret)
		ret = sc_set_checked(sc, S2MU005_REG_CHGR_CTRL6,
				     S2MU005_CHGR_COOL_CHG_CURR,
				     min(fast, 0x13U));
	/* Full below 150 mA, both thresholds */
	if (!ret)
		ret = sc_set_checked(sc, S2MU005_REG_CHGR_CTRL10, 0xff, 0x22);
	/* A weak charger is not pulled below 4.5 V */
	if (!ret)
		ret = regmap_update_bits(sc->regmap, S2MU005_REG_CHGR_CTRL1,
					 S2MU005_CHGR_VIN_DROP,
					 FIELD_PREP(S2MU005_CHGR_VIN_DROP,
						    SC_VIN_DROP_4V5));
	if (!ret)
		ret = regmap_set_bits(sc->regmap, S2MU005_REG_CHGR_CTRL12,
				      SC_CTRL12_MIVR);
	if (!ret)
		ret = sc_set_checked(sc, S2MU005_REG_CHGR_CTRL18,
				     SC_CTRL18_TIMERS, SC_CTRL18_90MIN_80S);
	if (!ret)
		sc->lim = *l;
	return ret;
}

static int sc_start(struct sc *sc)
{
	int ret;

	ret = sc_set_mode(sc, sc->rev >= 4 ? SC_MODE_BUCK : SC_MODE_OFF);
	/* The watchdog runs before the charging does */
	if (!ret)
		ret = regmap_clear_bits(sc->regmap, S2MU005_REG_CHGR_CTRL13,
					SC_CTRL13_WDT_CLEAR);
	if (!ret)
		ret = sc_set_checked(sc, S2MU005_REG_CHGR_CTRL12, SC_CTRL12_WDT,
				     SC_CTRL12_WDT_ON);
	if (!ret)
		ret = sc_set_mode(sc, SC_MODE_CHARGE);
	if (!ret)
		sc->charging = true;
	return ret;
}

/* What the chip's cable detection found (BC 1.2 and Apple chargers) */
static void sc_cable(struct sc *sc, struct sc_limits *l)
{
	unsigned int dev1 = 0, apple = 0;

	regmap_read(sc->regmap, S2MU005_REG_MUIC_DEV1, &dev1);
	regmap_read(sc->regmap, S2MU005_REG_MUIC_DEVAPPLE, &apple);

	/* A plain USB port, or not known: what every port can give */
	l->input_ma = 450;
	l->charge_ma = 450;

	if (dev1 & S2MU005_MUIC_DCP) {
		sc->usb_type = POWER_SUPPLY_USB_TYPE_DCP;
		l->input_ma = 1500;
		l->charge_ma = 1500;
	} else if (dev1 & S2MU005_MUIC_CDP) {
		sc->usb_type = POWER_SUPPLY_USB_TYPE_CDP;
		l->input_ma = 1000;
		l->charge_ma = 1000;
	} else if (dev1 & S2MU005_MUIC_SDP) {
		sc->usb_type = POWER_SUPPLY_USB_TYPE_SDP;
	} else if (apple & (S2MU005_MUIC_APPLE_CHG_1P0A |
			    S2MU005_MUIC_APPLE_CHG_2P0A |
			    S2MU005_MUIC_APPLE_CHG_2P4A)) {
		sc->usb_type = POWER_SUPPLY_USB_TYPE_APPLE_BRICK_ID;
		l->input_ma = 1000;
		l->charge_ma = 1000;
	} else {
		sc->usb_type = POWER_SUPPLY_USB_TYPE_UNKNOWN;
	}
}

/* Returns whether to charge, and sets the status shown to the user */
static bool sc_charge(struct sc *sc, struct sc_limits *l)
{
	unsigned int st0, st1, st3;
	enum sc_zone zone;
	int uv = 0;

	zone = sc_update_zone(sc);
	sc->status = POWER_SUPPLY_STATUS_NOT_CHARGING;
	if (zone == SC_OFF)
		return false;

	l->float_mv = 4350;
	l->recharge_uv = 4250000;
	if (zone == SC_REDUCED) {
		l->charge_ma = min(l->charge_ma, 900);
		l->float_mv = 4150;
		l->recharge_uv = 4000000;
	}

	if (!sc_battery_uv(&uv) && uv > SC_BATTERY_MAX_UV) {
		dev_warn_ratelimited(sc->dev, "battery at %d uV\n", uv);
		return false;
	}

	if (regmap_read(sc->regmap, S2MU005_REG_CHGR_STATUS0, &st0) ||
	    regmap_read(sc->regmap, S2MU005_REG_CHGR_STATUS1, &st1) ||
	    regmap_read(sc->regmap, S2MU005_REG_CHGR_STATUS3, &st3))
		return false;

	if (FIELD_GET(S2MU005_CHGR_VBUS_OVP, st1) ==
	    S2MU005_CHGR_VBUS_OVP_OVERVOLT) {
		dev_warn_ratelimited(sc->dev, "too much voltage on the cable\n");
		return false;
	}

	/* The watchdog stopped it: start again from the beginning */
	st3 = FIELD_GET(S2MU005_CHGR_EVT, st3);
	if (sc->charging && (st3 == S2MU005_CHGR_EVT_WDT_SUSP ||
			     st3 == S2MU005_CHGR_EVT_WDT_RST)) {
		dev_warn(sc->dev, "charging was stopped by the watchdog\n");
		sc->charging = false;
	}

	sc->status = POWER_SUPPLY_STATUS_CHARGING;
	if (sc->charging) {
		switch (FIELD_GET(S2MU005_CHGR_STAT, st0)) {
		case S2MU005_CHGR_STAT_DONE:
		case S2MU005_CHGR_STAT_DONE_FLAG:
			sc->status = POWER_SUPPLY_STATUS_FULL;
			/* A new start tops the battery up again */
			if (uv && uv < l->recharge_uv)
				sc->charging = false;
			break;
		}
	}

	return true;
}

static void sc_work(struct work_struct *work)
{
	struct sc *sc = container_of(work, struct sc, work.work);
	unsigned long delay = SC_POLL_IDLE_MS;
	struct sc_limits lim = {};
	bool was_online, online;
	unsigned int st0;
	int ret;

	mutex_lock(&sc->lock);

	ret = regmap_read(sc->regmap, S2MU005_REG_CHGR_STATUS0, &st0);
	if (ret) {
		/* No bus: the watchdog stops the charging */
		dev_err_ratelimited(sc->dev, "chip not answering (%d)\n", ret);
		delay = SC_POLL_DETECT_MS;
		goto out;
	}

	was_online = sc->online;
	online = st0 & (S2MU005_CHGR_VBUS | S2MU005_CHGR_WCIN);
	sc->online = online;

	if (!online) {
		sc->usb_type = POWER_SUPPLY_USB_TYPE_UNKNOWN;
		sc->status = POWER_SUPPLY_STATUS_DISCHARGING;
		sc->detect_tries = 0;
		sc_update_zone(sc);
		if (was_online || sc->charging)
			ret = sc_stop(sc);
		if (was_online)
			pm_relax(sc->dev);
		goto out;
	}

	/* The checks only run while the phone is awake */
	if (!was_online)
		pm_stay_awake(sc->dev);

	sc_cable(sc, &lim);
	/* The detection takes a moment after the cable goes in */
	if (sc->usb_type == POWER_SUPPLY_USB_TYPE_UNKNOWN && sc->detect_tries < 5) {
		sc->detect_tries++;
		delay = SC_POLL_DETECT_MS;
	} else {
		delay = SC_POLL_CABLE_MS;
	}

	if (!sc_charge(sc, &lim)) {
		ret = sc_stop(sc);
		goto out;
	}

	ret = sc_set_limits(sc, &lim);
	if (!ret && !sc->charging)
		ret = sc_start(sc);
	if (!ret)
		ret = regmap_set_bits(sc->regmap, S2MU005_REG_CHGR_CTRL13,
				      SC_CTRL13_WDT_CLEAR);
	if (ret) {
		dev_err_ratelimited(sc->dev, "settings refused (%d), not charging\n",
				    ret);
		sc->status = POWER_SUPPLY_STATUS_NOT_CHARGING;
		sc_stop(sc);
	}

out:
	mutex_unlock(&sc->lock);
	power_supply_changed(sc->psy);
	queue_delayed_work(system_freezable_wq, &sc->work, msecs_to_jiffies(delay));
}

static irqreturn_t sc_irq(int irq, void *data)
{
	struct sc *sc = data;

	/* Contacts bounce; the work looks at the state, not at the event */
	pm_wakeup_event(sc->dev, 1000);
	mod_delayed_work(system_freezable_wq, &sc->work, msecs_to_jiffies(200));

	return IRQ_HANDLED;
}

static const enum power_supply_property sc_props[] = {
	POWER_SUPPLY_PROP_STATUS,
	POWER_SUPPLY_PROP_HEALTH,
	POWER_SUPPLY_PROP_ONLINE,
	POWER_SUPPLY_PROP_USB_TYPE,
	POWER_SUPPLY_PROP_TEMP,
	POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT,
	POWER_SUPPLY_PROP_CONSTANT_CHARGE_CURRENT,
	POWER_SUPPLY_PROP_CONSTANT_CHARGE_VOLTAGE,
};

static int sc_get_property(struct power_supply *psy,
			   enum power_supply_property psp,
			   union power_supply_propval *val)
{
	struct sc *sc = power_supply_get_drvdata(psy);
	int ret = 0;

	mutex_lock(&sc->lock);
	switch (psp) {
	case POWER_SUPPLY_PROP_STATUS:
		val->intval = sc->status;
		break;
	case POWER_SUPPLY_PROP_HEALTH:
		if (!sc->temp_ok)
			val->intval = POWER_SUPPLY_HEALTH_UNSPEC_FAILURE;
		else if (sc->hot)
			val->intval = POWER_SUPPLY_HEALTH_OVERHEAT;
		else if (sc->cold)
			val->intval = POWER_SUPPLY_HEALTH_COLD;
		else
			val->intval = POWER_SUPPLY_HEALTH_GOOD;
		break;
	case POWER_SUPPLY_PROP_ONLINE:
		val->intval = sc->online;
		break;
	case POWER_SUPPLY_PROP_USB_TYPE:
		val->intval = sc->usb_type;
		break;
	case POWER_SUPPLY_PROP_TEMP:
		if (sc->temp_ok)
			val->intval = sc->temp;
		else
			ret = -ENODATA;
		break;
	case POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT:
		val->intval = sc->charging ? sc->lim.input_ma * 1000 : 0;
		break;
	case POWER_SUPPLY_PROP_CONSTANT_CHARGE_CURRENT:
		val->intval = sc->charging ? sc->lim.charge_ma * 1000 : 0;
		break;
	case POWER_SUPPLY_PROP_CONSTANT_CHARGE_VOLTAGE:
		val->intval = sc->charging ? sc->lim.float_mv * 1000 : 0;
		break;
	default:
		ret = -EINVAL;
	}
	mutex_unlock(&sc->lock);

	return ret;
}

static const struct power_supply_desc sc_desc = {
	.name = "s2mu005-charger",
	.type = POWER_SUPPLY_TYPE_USB,
	.properties = sc_props,
	.num_properties = ARRAY_SIZE(sc_props),
	.get_property = sc_get_property,
	.usb_types = BIT(POWER_SUPPLY_USB_TYPE_UNKNOWN) |
		     BIT(POWER_SUPPLY_USB_TYPE_SDP) |
		     BIT(POWER_SUPPLY_USB_TYPE_CDP) |
		     BIT(POWER_SUPPLY_USB_TYPE_DCP) |
		     BIT(POWER_SUPPLY_USB_TYPE_APPLE_BRICK_ID),
};

static void sc_cancel_work(void *data)
{
	struct sc *sc = data;

	/* The watchdog is left running: no driver, no charging */
	cancel_delayed_work_sync(&sc->work);
	if (sc->online)
		pm_relax(sc->dev);
}

static int sc_probe(struct platform_device *pdev)
{
	static const char * const irqs[] = {
		"attach", "detach", "vbus-on", "vbus-off",
	};
	struct device *dev = &pdev->dev;
	struct sec_pmic_dev *pmic = dev_get_drvdata(dev->parent);
	struct power_supply_config cfg = {};
	struct sc *sc;
	int i, irq, ret;

	sc = devm_kzalloc(dev, sizeof(*sc), GFP_KERNEL);
	if (!sc)
		return -ENOMEM;

	sc->dev = dev;
	sc->regmap = pmic->regmap_pmic;
	sc->status = POWER_SUPPLY_STATUS_UNKNOWN;
	sc->usb_type = POWER_SUPPLY_USB_TYPE_UNKNOWN;
	platform_set_drvdata(pdev, sc);

	ret = devm_mutex_init(dev, &sc->lock);
	if (ret)
		return ret;

	ret = regmap_read(sc->regmap, S2MU005_REG_ID, &sc->rev);
	if (ret)
		return dev_err_probe(dev, ret, "failed to read the revision\n");
	sc->rev = FIELD_GET(S2MU005_ID_MASK, sc->rev);
	/* The first chips need workarounds that no J5 was seen to use */
	if (sc->rev <= 2)
		return dev_err_probe(dev, -ENODEV, "revision %u: not supported\n",
				     sc->rev);

	/* The thermistor is described on the chip's node */
	device_set_of_node_from_dev(dev, dev->parent);
	sc->temp_adc = devm_iio_channel_get(dev, "battery-temp");
	if (IS_ERR(sc->temp_adc))
		return dev_err_probe(dev, PTR_ERR(sc->temp_adc),
				     "failed to get the battery thermistor\n");

	ret = devm_device_init_wakeup(dev);
	if (ret)
		return ret;

	cfg.drv_data = sc;
	cfg.fwnode = dev_fwnode(dev);
	sc->psy = devm_power_supply_register(dev, &sc_desc, &cfg);
	if (IS_ERR(sc->psy))
		return dev_err_probe(dev, PTR_ERR(sc->psy),
				     "failed to register the power supply\n");

	INIT_DELAYED_WORK(&sc->work, sc_work);
	ret = devm_add_action_or_reset(dev, sc_cancel_work, sc);
	if (ret)
		return ret;

	for (i = 0; i < ARRAY_SIZE(irqs); i++) {
		irq = platform_get_irq_byname(pdev, irqs[i]);
		if (irq < 0)
			return irq;
		ret = devm_request_threaded_irq(dev, irq, NULL, sc_irq,
						IRQF_ONESHOT, irqs[i], sc);
		if (ret)
			return dev_err_probe(dev, ret, "failed to request %s\n",
					     irqs[i]);
	}

	dev_info(dev, "S2MU005 revision %u\n", sc->rev);
	queue_delayed_work(system_freezable_wq, &sc->work, 0);

	return 0;
}

static const struct platform_device_id sc_id_table[] = {
	{ "s2mu005-charger" },
	{ }
};
MODULE_DEVICE_TABLE(platform, sc_id_table);

static struct platform_driver sc_driver = {
	.driver = {
		.name = "s2mu005-safe-charger",
	},
	.probe = sc_probe,
	.id_table = sc_id_table,
};
module_platform_driver(sc_driver);

MODULE_DESCRIPTION("Temperature-controlled charging with the Samsung S2MU005");
MODULE_LICENSE("GPL");
MODULE_IMPORT_NS("IIO_CONSUMER");
