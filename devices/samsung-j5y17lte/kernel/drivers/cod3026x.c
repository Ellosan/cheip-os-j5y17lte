// SPDX-License-Identifier: GPL-2.0-only
/*
 * Samsung COD3026X audio codec: headphones, earpiece and microphones.
 *
 * Register sequences from Samsung's cod3026x.c (Galaxy J5 2017 kernel source,
 * Copyright (c) 2014 Samsung Electronics Co. Ltd.). Not taken over: the
 * speaker output, which this phone does not use, line in, the second
 * microphone and the headset buttons.
 *
 * The supply stays on once the codec is set up. Its master clock comes from
 * the SoC's audio mixer and runs only during a stream; at other times writes
 * stay in the register cache. The sound card links the two devices' power.
 */

#include <linux/delay.h>
#include <linux/i2c.h>
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/pm_runtime.h>
#include <linux/regmap.h>
#include <linux/regulator/consumer.h>
#include <sound/jack.h>
#include <sound/pcm_params.h>
#include <sound/soc.h>
#include <sound/tlv.h>

#define COD_PD_REF		0x10
#define   PDB_VMID			BIT(5)
#define   PDB_IGEN			BIT(4)
#define   PDB_IGEN_AD			BIT(3)
#define   PDB_MCB1			BIT(2)
#define   PDB_MCB2			BIT(1)
#define   PDB_MCB_LDO			BIT(0)
#define COD_PD_AD1		0x11
#define   PDB_MIX			GENMASK(7, 6)
#define   EN_DSM_PREQ			GENMASK(5, 4)
#define   PDB_DSM			GENMASK(3, 2)
#define   RESETB_DSM			GENMASK(1, 0)
#define COD_PD_AD2		0x12
#define   PDB_MIC1			(BIT(5) | BIT(2))
#define   PDB_MIC3			(BIT(3) | BIT(0))
#define COD_PWAUTO_DA		0x17
#define   PW_AUTO_DA			BIT(4)
#define   APW_HP			BIT(1)
#define   APW_EP			BIT(0)
#define COD_CTRL_REF		0x18
#define   CTMF_VMID			GENMASK(7, 6)
#define   CTMF_VMID_5K			(0 << 6)
#define   CTMF_VMID_50K			(1 << 6)
#define   CTRV_MCB1			GENMASK(5, 4)
#define   CTRV_MCB1_2V8			(1 << 4)
#define   CTRM_MCB2			BIT(3)
#define COD_SV_HP		0x19
#define   SKIP_HP_SV			BIT(5)
#define COD_VOL_AD1		0x20
#define COD_VOL_AD3		0x22
#define COD_MIX_AD1		0x23
#define   EN_MIX_MIC1			GENMASK(5, 4)
#define   EN_MIX_MIC3			GENMASK(1, 0)
#define COD_VOL_HPL		0x30
#define COD_VOL_HPR		0x31
#define   VOL_HP_START			0x1a
#define COD_VOL_EP_SPK		0x32
#define COD_CTRL_EP		0x33
#define   CTMV_CP_MODE			GENMASK(5, 4)
#define COD_MIX_DA1		0x36
#define   EN_HP_MIX_DCT			(BIT(7) | BIT(2))
#define COD_MIX_DA2		0x37
#define   EN_EP_MIX_DCTL		BIT(7)
#define COD_DIGITAL_POWER	0x40
#define   PDB_ADCDIG			BIT(7)
#define   RSTB_DAT_AD			BIT(6)
#define   PDB_DACDIG			BIT(5)
#define   RSTB_DAT_DA			BIT(4)
#define COD_FORMAT		0x41
#define   WORD_LENGTH			GENMASK(7, 6)
#define   WORD_LENGTH_24		(2 << 6)
#define   FORMAT_I2S			BIT(3)
#define   FORMAT_LRJ			BIT(2)
#define   BCLK_POL			BIT(1)
#define   LRCLK_POL			BIT(0)
#define COD_ADC1		0x42
#define   ADC_MUTE			BIT(0)
#define COD_ADC_L_VOL		0x43
#define COD_ADC_R_VOL		0x44
#define COD_DAC1		0x50
#define   DAC_SOFT_MUTE			BIT(1)
#define COD_DAC_L_VOL		0x51
#define COD_DAC_R_VOL		0x52
#define COD_DNC1		0x54
#define   EN_DNC			BIT(7)
#define   DNC_START_GAIN		BIT(6)
#define COD_DNC2		0x55
#define   DNC_MAX_GAIN			GENMASK(4, 0)
#define COD_DNC4		0x57
#define   DNC_WINSEL			GENMASK(7, 5)
#define   DNC_WINSEL_20HZ		(7 << 5)
#define COD_DNC7		0x5a
#define COD_DNC9		0x5c
#define COD_CLK1_AD		0x70
#define   SEL_CHCLK_AD			GENMASK(5, 4)
#define COD_AD_TRIM1		0x75
#define COD_CHOP_DA		0x76
#define   EN_HP_CHOP			BIT(4)
#define   EN_EP_CHOP			BIT(3)
#define   EN_SPK_PGA_CHOP		BIT(2)
#define COD_CTRL_CP		0x77
#define COD_AD_TRIM2		0x78	/* also the microphone selection */
#define   EN_MIC3_BIT			6
#define   EN_MIC1_BIT			4
#define   EN_MIC_ALL			GENMASK(7, 4)

#define COD_IRQ1PEND		0x01
#define COD_IRQ2PEND		0x02
#define COD_IRQ3PEND		0x03
#define   IRQ_JACK			BIT(0)
#define   IRQ_MIC			BIT(1)
#define COD_IRQ5PEND		0x05
#define COD_IRQ1M		0x06
#define COD_IRQ2M		0x07
#define COD_IRQ3M		0x08
#define COD_IRQ4M		0x09
#define COD_IRQ5M		0x0a
#define COD_STATUS1		0x0b
#define   STATUS1_MIC			BIT(1)
#define   STATUS1_JACK			BIT(0)
#define COD_DET_ON		0x81
#define   EN_PDB_JD_CLK			BIT(1)
#define COD_MIC_BIAS		0x82
#define   CTRV_MCB2_LDO			GENMASK(3, 0)
#define COD_JACK_DET2		0x84
#define COD_MIC_DET		0x85
#define COD_DET_TIME		0x86
#define COD_LDO_DIG		0x87
#define COD_KEY_TIME		0x88
#define COD_MICBIAS2		0x8b

/* Factory trim, loaded by the codec itself when it starts */
#define COD_OTP_FIRST		0xd0
#define COD_OFFSET_DAL		0xd4
#define COD_OFFSET_DAR		0xd5
#define COD_TRIM_EP		0xd7
#define COD_CTRL_SPKS1		0xdd
#define COD_MAX_REGISTER	0xde

struct cod3026x {
	struct device *dev;
	struct regmap *regmap;
	struct snd_soc_jack *jack;
	unsigned int offset_dal, offset_dar;
	bool ready;
	int irq;
};

static bool cod3026x_volatile_reg(struct device *dev, unsigned int reg)
{
	switch (reg) {
	case 0x01 ... 0x05:
	case 0x0b ... 0x0d:
	case 0x61 ... 0x62:
	case 0x80 ... 0x8b:
		return true;
	default:
		return false;
	}
}

static bool cod3026x_readable_reg(struct device *dev, unsigned int reg)
{
	switch (reg) {
	case 0x01 ... 0x0d:
	case 0x10 ... 0x1c:
	case 0x20 ... 0x26:
	case 0x30 ... 0x38:
	case 0x40 ... 0x44:
	case 0x50 ... 0x62:
	case 0x70 ... 0x7a:
	case 0x80 ... 0x8b:
	case COD_OTP_FIRST ... COD_MAX_REGISTER:
		return true;
	default:
		return false;
	}
}

static bool cod3026x_writeable_reg(struct device *dev, unsigned int reg)
{
	switch (reg) {
	case 0x01 ... 0x05:
	case 0x0b ... 0x0d:
		return false;
	default:
		return cod3026x_readable_reg(dev, reg);
	}
}

static const struct regmap_config cod3026x_regmap = {
	.reg_bits = 8,
	.val_bits = 8,
	.max_register = COD_MAX_REGISTER,
	.volatile_reg = cod3026x_volatile_reg,
	.readable_reg = cod3026x_readable_reg,
	.writeable_reg = cod3026x_writeable_reg,
	.use_single_read = true,
	.use_single_write = true,
	.cache_type = REGCACHE_MAPLE,
};

/* 0x00-0x86: +12 to -55 dB, then larger steps down to -84 dB at 0x96 */
static const DECLARE_TLV_DB_RANGE(cod_dvol_tlv,
	0x00, 0x01, TLV_DB_SCALE_ITEM(-8400, 600, 0),
	0x02, 0x04, TLV_DB_SCALE_ITEM(-7200, 200, 0),
	0x05, 0x0f, TLV_DB_SCALE_ITEM(-6600, 100, 0),
	0x10, 0x96, TLV_DB_SCALE_ITEM(-5500, 50, 0)
);
static const DECLARE_TLV_DB_SCALE(cod_pga_tlv, -1650, 150, 0);
static const DECLARE_TLV_DB_SCALE(cod_ep_tlv, 0, 100, 0);

/* What both sides play: a call comes in the left channel only */
static const char * const cod_mono_text[] = {
	"Disable", "R", "L", "LR-Invert", "(L+R)/2", "L+R",
};
static SOC_ENUM_SINGLE_DECL(cod_mono_enum, COD_DAC1, 4, cod_mono_text);

static const struct snd_kcontrol_new cod3026x_controls[] = {
	SOC_ENUM("Mono Mix Mode", cod_mono_enum),
	SOC_DOUBLE_R_TLV("DAC Playback Volume", COD_DAC_L_VOL, COD_DAC_R_VOL,
			 0, 0x96, 1, cod_dvol_tlv),
	SOC_SINGLE("DAC Playback Switch", COD_DAC1, 1, 1, 1),
	SOC_SINGLE_TLV("Earpiece Playback Volume", COD_VOL_EP_SPK, 4, 12, 0,
		       cod_ep_tlv),
	SOC_SINGLE("Headphone Max Gain", COD_DNC2, 0, 24, 0),
	SOC_DOUBLE_R_TLV("Capture Volume", COD_ADC_L_VOL, COD_ADC_R_VOL,
			 0, 0x96, 1, cod_dvol_tlv),
	SOC_SINGLE("Main Mic Boost", COD_VOL_AD1, 5, 3, 0),
	SOC_SINGLE_TLV("Main Mic Volume", COD_VOL_AD1, 0, 31, 1, cod_pga_tlv),
	SOC_SINGLE("Headset Mic Boost", COD_VOL_AD3, 5, 3, 0),
	SOC_SINGLE_TLV("Headset Mic Volume", COD_VOL_AD3, 0, 31, 1, cod_pga_tlv),
};

static struct cod3026x *cod_from_widget(struct snd_soc_dapm_widget *w)
{
	return snd_soc_component_get_drvdata(snd_soc_dapm_to_component(w->dapm));
}

static int cod_dac_ev(struct snd_soc_dapm_widget *w, struct snd_kcontrol *k,
		      int event)
{
	struct regmap *map = cod_from_widget(w)->regmap;

	if (event == SND_SOC_DAPM_PRE_PMU) {
		regmap_set_bits(map, COD_DIGITAL_POWER, PDB_DACDIG);
		regmap_clear_bits(map, COD_DIGITAL_POWER, RSTB_DAT_DA);
		regmap_set_bits(map, COD_DIGITAL_POWER, RSTB_DAT_DA);
	} else {
		regmap_clear_bits(map, COD_DIGITAL_POWER, RSTB_DAT_DA);
		regmap_clear_bits(map, COD_DIGITAL_POWER, PDB_DACDIG);
	}

	return 0;
}

/* The DAC offset trim depends on the output in use */
static void cod_update_offsets(struct cod3026x *cod, unsigned int outputs)
{
	unsigned int ep = 0;

	if (outputs == EN_HP_CHOP) {
		regmap_write(cod->regmap, COD_OFFSET_DAL, cod->offset_dal);
		regmap_write(cod->regmap, COD_OFFSET_DAR, cod->offset_dar);
		return;
	}

	if (outputs == EN_EP_CHOP) {
		regmap_read(cod->regmap, COD_TRIM_EP, &ep);
		regmap_write(cod->regmap, COD_OFFSET_DAL, ep);
	} else {
		regmap_write(cod->regmap, COD_OFFSET_DAL, 0);
		regmap_write(cod->regmap, COD_OFFSET_DAR, 0);
	}

	regmap_clear_bits(cod->regmap, COD_DNC1, EN_DNC);
	usleep_range(100, 200);
}

/*
 * The outputs that are on. Samsung takes the switches, of which only one is
 * ever set; here both may be, and the plug decides.
 */
static unsigned int cod_outputs(struct cod3026x *cod)
{
	unsigned int power = 0;

	regmap_read(cod->regmap, COD_PWAUTO_DA, &power);

	return (power & APW_HP ? EN_HP_CHOP : 0) |
	       (power & APW_EP ? EN_EP_CHOP : 0);
}

static int cod_hp_ev(struct snd_soc_dapm_widget *w, struct snd_kcontrol *k,
		     int event)
{
	struct cod3026x *cod = cod_from_widget(w);
	struct regmap *map = cod->regmap;
	unsigned int outputs = cod_outputs(cod) | EN_HP_CHOP;

	switch (event) {
	case SND_SOC_DAPM_PRE_PMU:
		regmap_set_bits(map, COD_DNC1, DNC_START_GAIN);
		regmap_write(map, COD_DNC7, VOL_HP_START);
		regmap_set_bits(map, COD_DNC1, EN_DNC);
		usleep_range(100, 200);
		regmap_clear_bits(map, COD_DNC1, EN_DNC);
		regmap_write(map, COD_VOL_HPL, VOL_HP_START);
		regmap_write(map, COD_VOL_HPR, VOL_HP_START);
		regmap_set_bits(map, COD_SV_HP, SKIP_HP_SV);
		cod_update_offsets(cod, outputs);
		regmap_update_bits(map, COD_DNC4, DNC_WINSEL, DNC_WINSEL_20HZ);
		usleep_range(100, 200);
		break;
	case SND_SOC_DAPM_POST_PMU:
		regmap_set_bits(map, COD_PWAUTO_DA, PW_AUTO_DA | APW_HP);
		regmap_set_bits(map, COD_MIX_DA1, EN_HP_MIX_DCT);
		msleep(180);
		regmap_clear_bits(map, COD_SV_HP, SKIP_HP_SV);
		if (outputs == EN_HP_CHOP) {
			msleep(6);
			regmap_set_bits(map, COD_DNC1, EN_DNC);
		}
		break;
	case SND_SOC_DAPM_PRE_PMD:
		regmap_clear_bits(map, COD_DNC1, EN_DNC);
		regmap_set_bits(map, COD_SV_HP, SKIP_HP_SV);
		regmap_clear_bits(map, COD_PWAUTO_DA, outputs == EN_HP_CHOP ?
				  PW_AUTO_DA | APW_HP : APW_HP);
		regmap_clear_bits(map, COD_MIX_DA1, EN_HP_MIX_DCT);
		msleep(40);
		regmap_clear_bits(map, COD_SV_HP, SKIP_HP_SV);
		break;
	}

	return 0;
}

static int cod_ep_ev(struct snd_soc_dapm_widget *w, struct snd_kcontrol *k,
		     int event)
{
	struct cod3026x *cod = cod_from_widget(w);
	struct regmap *map = cod->regmap;
	unsigned int outputs = cod_outputs(cod) | EN_EP_CHOP;

	if (event == SND_SOC_DAPM_PRE_PMU) {
		cod_update_offsets(cod, outputs);
		regmap_set_bits(map, COD_PWAUTO_DA, PW_AUTO_DA | APW_EP);
		regmap_set_bits(map, COD_MIX_DA2, EN_EP_MIX_DCTL);
		msleep(136);
	} else {
		regmap_clear_bits(map, COD_PWAUTO_DA, outputs == EN_EP_CHOP ?
				  PW_AUTO_DA | APW_EP : APW_EP);
		usleep_range(100, 200);
		regmap_clear_bits(map, COD_MIX_DA2, EN_EP_MIX_DCTL);
		usleep_range(100, 200);
	}

	return 0;
}

static int cod_vmid_ev(struct snd_soc_dapm_widget *w, struct snd_kcontrol *k,
		       int event)
{
	struct regmap *map = cod_from_widget(w)->regmap;

	if (event == SND_SOC_DAPM_PRE_PMU) {
		regmap_set_bits(map, COD_ADC1, ADC_MUTE);
		regmap_set_bits(map, COD_DIGITAL_POWER, PDB_ADCDIG);
		regmap_clear_bits(map, COD_DIGITAL_POWER, RSTB_DAT_AD);
		regmap_set_bits(map, COD_DIGITAL_POWER, RSTB_DAT_AD);

		regmap_set_bits(map, COD_PD_REF, PDB_VMID);
		regmap_update_bits(map, COD_CTRL_REF, CTMF_VMID, CTMF_VMID_5K);
		regmap_set_bits(map, COD_PD_AD1, EN_DSM_PREQ);
		msleep(140);
		regmap_update_bits(map, COD_CTRL_REF, CTMF_VMID, CTMF_VMID_50K);
		regmap_set_bits(map, COD_PD_REF, PDB_IGEN);
		usleep_range(100, 200);
	} else {
		regmap_clear_bits(map, COD_PD_REF, PDB_IGEN);
		regmap_clear_bits(map, COD_PD_REF, PDB_VMID);
		regmap_clear_bits(map, COD_DIGITAL_POWER, RSTB_DAT_AD);
		regmap_clear_bits(map, COD_DIGITAL_POWER, PDB_ADCDIG);
	}

	return 0;
}

/* w->shift is the microphone's bit in COD_AD_TRIM2 */
static int cod_mic_ev(struct snd_soc_dapm_widget *w, struct snd_kcontrol *k,
		      int event)
{
	struct regmap *map = cod_from_widget(w)->regmap;
	bool mic1 = w->shift == EN_MIC1_BIT;
	unsigned int power = mic1 ? PDB_MIC1 : PDB_MIC3;
	unsigned int mix = mic1 ? EN_MIX_MIC1 : EN_MIX_MIC3;
	unsigned int others = 0;

	if (event == SND_SOC_DAPM_PRE_PMU) {
		regmap_clear_bits(map, COD_MIX_AD1, mix);
		regmap_set_bits(map, COD_PD_REF, PDB_IGEN_AD);
		regmap_set_bits(map, COD_PD_AD2, power);
		regmap_set_bits(map, COD_PD_AD1, PDB_MIX);
		regmap_set_bits(map, COD_PD_AD1, PDB_DSM);
		regmap_set_bits(map, COD_MIX_AD1, mix);
		regmap_clear_bits(map, COD_PD_AD1, EN_DSM_PREQ);
		regmap_set_bits(map, COD_PD_AD1, RESETB_DSM);
		return 0;
	}

	regmap_read(map, COD_AD_TRIM2, &others);
	others &= EN_MIC_ALL & ~BIT(w->shift);

	if (!others) {
		regmap_clear_bits(map, COD_PD_AD1, RESETB_DSM);
		regmap_clear_bits(map, COD_PD_AD1, PDB_DSM);
		regmap_clear_bits(map, COD_PD_AD1, PDB_MIX);
	}
	regmap_clear_bits(map, COD_MIX_AD1, mix);
	regmap_clear_bits(map, COD_PD_AD2, power);
	if (!others)
		regmap_clear_bits(map, COD_PD_REF, PDB_IGEN_AD);

	return 0;
}

static int cod_adc_ev(struct snd_soc_dapm_widget *w, struct snd_kcontrol *k,
		      int event)
{
	struct regmap *map = cod_from_widget(w)->regmap;

	if (event == SND_SOC_DAPM_POST_PMU) {
		/* the converters settle before the samples are let through */
		msleep(220);
		regmap_clear_bits(map, COD_ADC1, ADC_MUTE);
	} else {
		regmap_set_bits(map, COD_ADC1, ADC_MUTE);
	}

	return 0;
}

static int cod_bias2_ev(struct snd_soc_dapm_widget *w, struct snd_kcontrol *k,
			int event)
{
	regmap_assign_bits(cod_from_widget(w)->regmap, COD_CTRL_REF, CTRM_MCB2,
			   event == SND_SOC_DAPM_PRE_PMU);

	return 0;
}

static const struct snd_kcontrol_new cod_hp_switch =
	SOC_DAPM_SINGLE("Switch", COD_CHOP_DA, 4, 1, 0);
static const struct snd_kcontrol_new cod_ep_switch =
	SOC_DAPM_SINGLE("Switch", COD_CHOP_DA, 3, 1, 0);
static const struct snd_kcontrol_new cod_mic1_switch =
	SOC_DAPM_SINGLE("Switch", COD_AD_TRIM2, EN_MIC1_BIT, 1, 0);
static const struct snd_kcontrol_new cod_mic3_switch =
	SOC_DAPM_SINGLE("Switch", COD_AD_TRIM2, EN_MIC3_BIT, 1, 0);

static const struct snd_soc_dapm_widget cod3026x_widgets[] = {
	SND_SOC_DAPM_DAC_E("DAC", "AIF Playback", SND_SOC_NOPM, 0, 0, cod_dac_ev,
			   SND_SOC_DAPM_PRE_PMU | SND_SOC_DAPM_PRE_PMD),
	SND_SOC_DAPM_SWITCH("Headphone Playback", SND_SOC_NOPM, 0, 0,
			    &cod_hp_switch),
	SND_SOC_DAPM_SWITCH("Earpiece Playback", SND_SOC_NOPM, 0, 0,
			    &cod_ep_switch),
	SND_SOC_DAPM_OUT_DRV_E("HPDRV", SND_SOC_NOPM, 0, 0, NULL, 0, cod_hp_ev,
			       SND_SOC_DAPM_PRE_PMU | SND_SOC_DAPM_POST_PMU |
			       SND_SOC_DAPM_PRE_PMD),
	SND_SOC_DAPM_OUT_DRV_E("EPDRV", SND_SOC_NOPM, 0, 0, NULL, 0, cod_ep_ev,
			       SND_SOC_DAPM_PRE_PMU | SND_SOC_DAPM_PRE_PMD),
	SND_SOC_DAPM_OUTPUT("HPOUT"),
	SND_SOC_DAPM_OUTPUT("EPOUT"),

	SND_SOC_DAPM_INPUT("IN1"),
	SND_SOC_DAPM_INPUT("IN3"),
	SND_SOC_DAPM_SUPPLY_S("MICBIAS LDO", 0, COD_PD_REF, 0, 0, NULL, 0),
	SND_SOC_DAPM_SUPPLY_S("MICBIAS1", 1, COD_PD_REF, 2, 0, NULL, 0),
	SND_SOC_DAPM_SUPPLY_S("MICBIAS2", 1, COD_PD_REF, 1, 0, cod_bias2_ev,
			      SND_SOC_DAPM_PRE_PMU | SND_SOC_DAPM_POST_PMD),
	SND_SOC_DAPM_SUPPLY_S("VMID", 2, SND_SOC_NOPM, 0, 0, cod_vmid_ev,
			      SND_SOC_DAPM_PRE_PMU | SND_SOC_DAPM_POST_PMD),
	SND_SOC_DAPM_PGA_E("MIC1 PGA", SND_SOC_NOPM, EN_MIC1_BIT, 0, NULL, 0,
			   cod_mic_ev, SND_SOC_DAPM_PRE_PMU | SND_SOC_DAPM_PRE_PMD),
	SND_SOC_DAPM_PGA_E("MIC3 PGA", SND_SOC_NOPM, EN_MIC3_BIT, 0, NULL, 0,
			   cod_mic_ev, SND_SOC_DAPM_PRE_PMU | SND_SOC_DAPM_PRE_PMD),
	SND_SOC_DAPM_SWITCH("Main Mic Capture", SND_SOC_NOPM, 0, 0,
			    &cod_mic1_switch),
	SND_SOC_DAPM_SWITCH("Headset Mic Capture", SND_SOC_NOPM, 0, 0,
			    &cod_mic3_switch),
	SND_SOC_DAPM_ADC_E("ADC", "AIF Capture", SND_SOC_NOPM, 0, 0, cod_adc_ev,
			   SND_SOC_DAPM_POST_PMU | SND_SOC_DAPM_PRE_PMD),
};

static const struct snd_soc_dapm_route cod3026x_routes[] = {
	{ "Headphone Playback", "Switch", "DAC" },
	{ "HPDRV", NULL, "Headphone Playback" },
	{ "HPOUT", NULL, "HPDRV" },
	{ "Earpiece Playback", "Switch", "DAC" },
	{ "EPDRV", NULL, "Earpiece Playback" },
	{ "EPOUT", NULL, "EPDRV" },

	{ "MICBIAS1", NULL, "MICBIAS LDO" },
	{ "MICBIAS2", NULL, "MICBIAS LDO" },
	{ "MIC1 PGA", NULL, "IN1" },
	{ "MIC1 PGA", NULL, "VMID" },
	{ "Main Mic Capture", "Switch", "MIC1 PGA" },
	{ "ADC", NULL, "Main Mic Capture" },
	{ "MIC3 PGA", NULL, "IN3" },
	{ "MIC3 PGA", NULL, "VMID" },
	{ "Headset Mic Capture", "Switch", "MIC3 PGA" },
	{ "ADC", NULL, "Headset Mic Capture" },
};

static int cod3026x_set_fmt(struct snd_soc_dai *dai, unsigned int fmt)
{
	struct cod3026x *cod = snd_soc_component_get_drvdata(dai->component);
	unsigned int val;

	if ((fmt & SND_SOC_DAIFMT_CLOCK_PROVIDER_MASK) != SND_SOC_DAIFMT_CBC_CFC)
		return -EINVAL;

	switch (fmt & SND_SOC_DAIFMT_FORMAT_MASK) {
	case SND_SOC_DAIFMT_I2S:
		val = FORMAT_I2S;
		break;
	case SND_SOC_DAIFMT_LEFT_J:
		val = FORMAT_LRJ;
		break;
	default:
		return -EINVAL;
	}

	switch (fmt & SND_SOC_DAIFMT_INV_MASK) {
	case SND_SOC_DAIFMT_NB_NF:
		break;
	case SND_SOC_DAIFMT_IB_IF:
		val |= BCLK_POL | LRCLK_POL;
		break;
	case SND_SOC_DAIFMT_IB_NF:
		val |= BCLK_POL;
		break;
	case SND_SOC_DAIFMT_NB_IF:
		val |= LRCLK_POL;
		break;
	default:
		return -EINVAL;
	}

	return regmap_update_bits(cod->regmap, COD_FORMAT, FORMAT_I2S |
				  FORMAT_LRJ | BCLK_POL | LRCLK_POL, val);
}

/* The audio mixer always sends 24 bit in 64 clocks per frame */
static int cod3026x_hw_params(struct snd_pcm_substream *substream,
			      struct snd_pcm_hw_params *params,
			      struct snd_soc_dai *dai)
{
	struct cod3026x *cod = snd_soc_component_get_drvdata(dai->component);

	return regmap_update_bits(cod->regmap, COD_FORMAT, WORD_LENGTH,
				  WORD_LENGTH_24);
}

static const struct snd_soc_dai_ops cod3026x_dai_ops = {
	.set_fmt = cod3026x_set_fmt,
	.hw_params = cod3026x_hw_params,
};

static struct snd_soc_dai_driver cod3026x_dai = {
	.name = "cod3026x-aif",
	.playback = {
		.stream_name = "AIF Playback",
		.channels_min = 2,
		.channels_max = 2,
		.rates = SNDRV_PCM_RATE_48000,
		.formats = SNDRV_PCM_FMTBIT_S16_LE | SNDRV_PCM_FMTBIT_S24_LE,
	},
	.capture = {
		.stream_name = "AIF Capture",
		.channels_min = 2,
		.channels_max = 2,
		.rates = SNDRV_PCM_RATE_48000,
		.formats = SNDRV_PCM_FMTBIT_S16_LE | SNDRV_PCM_FMTBIT_S24_LE,
	},
	.ops = &cod3026x_dai_ops,
	.symmetric_rate = 1,
};

static void cod3026x_report_jack(struct cod3026x *cod)
{
	unsigned int status = 0;
	int report = 0;

	if (regmap_read(cod->regmap, COD_STATUS1, &status))
		return;

	if (status & STATUS1_JACK)
		report = status & STATUS1_MIC ? SND_JACK_HEADSET :
						SND_JACK_HEADPHONE;

	snd_soc_jack_report(cod->jack, report, SND_JACK_HEADSET);
}

static irqreturn_t cod3026x_irq(int irq, void *data)
{
	struct cod3026x *cod = data;
	unsigned int reg, val, jack = 0;

	if (pm_runtime_resume_and_get(cod->dev))
		return IRQ_NONE;

	/* reading the pending registers clears them */
	for (reg = COD_IRQ1PEND; reg <= COD_IRQ5PEND; reg++) {
		if (regmap_read(cod->regmap, reg, &val))
			break;
		if (reg == COD_IRQ2PEND || reg == COD_IRQ3PEND)
			jack |= val & (IRQ_JACK | IRQ_MIC);
	}

	if (jack) {
		msleep(300);
		cod3026x_report_jack(cod);
	}

	pm_runtime_put(cod->dev);

	return reg > COD_IRQ5PEND ? IRQ_HANDLED : IRQ_NONE;
}

static int cod3026x_set_jack(struct snd_soc_component *component,
			     struct snd_soc_jack *jack, void *data)
{
	struct cod3026x *cod = snd_soc_component_get_drvdata(component);
	int ret;

	if (!jack || cod->jack || cod->irq <= 0)
		return 0;

	ret = pm_runtime_resume_and_get(cod->dev);
	if (ret)
		return ret;

	cod->jack = jack;
	ret = devm_request_threaded_irq(cod->dev, cod->irq, NULL, cod3026x_irq,
					IRQF_ONESHOT, "cod3026x", cod);
	if (ret)
		cod->jack = NULL;
	else
		cod3026x_report_jack(cod);

	pm_runtime_put(cod->dev);

	return ret;
}

static const struct reg_sequence cod3026x_init_seq[] = {
	/* only the socket's two contacts interrupt */
	{ COD_IRQ1M, 0xff },
	{ COD_IRQ2M, 0xfc },
	{ COD_IRQ3M, 0xfc },
	{ COD_IRQ4M, 0xff },
	{ COD_IRQ5M, 0xff },
	{ COD_DET_ON, 0x42, 1000 },
	{ COD_DET_ON, 0x43 },
	{ COD_MIC_DET, 0xff },
	{ COD_DET_TIME, 0xff },
	{ COD_LDO_DIG, 0x0f },
	{ COD_KEY_TIME, 0xf2 },
	{ COD_MICBIAS2, 0x0b },
	{ COD_ADC1, 0x0c },			/* high pass at 100 Hz */
	{ COD_DNC7, VOL_HP_START },
	{ COD_CTRL_CP, 0x02 },
	{ COD_CTRL_SPKS1, 0x82 },
	{ COD_AD_TRIM1, 0x11 },
	{ COD_AD_TRIM2, 0x01 },
	{ COD_DNC9, 0x81 },			/* gain steps at zero crossings */
};

/* Runs with the master clock on: the sound card holds the mixer awake */
static int cod3026x_component_probe(struct snd_soc_component *component)
{
	struct cod3026x *cod = snd_soc_component_get_drvdata(component);
	unsigned int reg, val;
	int ret;

	if (cod->ready)
		return 0;

	ret = pm_runtime_resume_and_get(cod->dev);
	if (ret)
		return ret;

	/* the factory trim is there 15 ms after the detection clock starts */
	ret = regmap_set_bits(cod->regmap, COD_DET_ON, EN_PDB_JD_CLK);
	if (ret) {
		dev_err(cod->dev, "no answer from the codec: %d\n", ret);
		goto out;
	}
	usleep_range(15000, 16000);

	/* fill the cache, which serves reads while the clock is off */
	for (reg = 0; reg <= COD_MAX_REGISTER; reg++) {
		if (!cod3026x_readable_reg(cod->dev, reg) ||
		    cod3026x_volatile_reg(cod->dev, reg))
			continue;
		ret = regmap_read(cod->regmap, reg, &val);
		if (ret)
			goto out;
	}
	regmap_read(cod->regmap, COD_OFFSET_DAL, &cod->offset_dal);
	regmap_read(cod->regmap, COD_OFFSET_DAR, &cod->offset_dar);

	ret = regmap_multi_reg_write(cod->regmap, cod3026x_init_seq,
				     ARRAY_SIZE(cod3026x_init_seq));
	if (ret)
		goto out;

	regmap_clear_bits(cod->regmap, COD_CHOP_DA,
			  EN_HP_CHOP | EN_EP_CHOP | EN_SPK_PGA_CHOP);
	/* microphone bias: 2.8 V for both, 3.3 V before them */
	regmap_update_bits(cod->regmap, COD_CTRL_REF, CTRV_MCB1, CTRV_MCB1_2V8);
	regmap_update_bits(cod->regmap, COD_MIC_BIAS, CTRV_MCB2_LDO, 0x07);
	regmap_clear_bits(cod->regmap, COD_CLK1_AD, SEL_CHCLK_AD);
	/* headphones as the stock mixer: charge pump at VDD, at most 12 dB */
	regmap_clear_bits(cod->regmap, COD_CTRL_EP, CTMV_CP_MODE);
	regmap_update_bits(cod->regmap, COD_DNC2, DNC_MAX_GAIN, 12);
	cod->ready = true;
out:
	pm_runtime_put(cod->dev);

	return ret;
}

static const struct snd_soc_component_driver cod3026x_component = {
	.probe = cod3026x_component_probe,
	.set_jack = cod3026x_set_jack,
	.controls = cod3026x_controls,
	.num_controls = ARRAY_SIZE(cod3026x_controls),
	.dapm_widgets = cod3026x_widgets,
	.num_dapm_widgets = ARRAY_SIZE(cod3026x_widgets),
	.dapm_routes = cod3026x_routes,
	.num_dapm_routes = ARRAY_SIZE(cod3026x_routes),
	.idle_bias_on = 0,
	.endianness = 1,
};

static int cod3026x_runtime_suspend(struct device *dev)
{
	struct cod3026x *cod = dev_get_drvdata(dev);

	regcache_cache_only(cod->regmap, true);
	regcache_mark_dirty(cod->regmap);

	return 0;
}

static int cod3026x_runtime_resume(struct device *dev)
{
	struct cod3026x *cod = dev_get_drvdata(dev);

	regcache_cache_only(cod->regmap, false);

	return cod->ready ? regcache_sync(cod->regmap) : 0;
}

static const struct dev_pm_ops cod3026x_pm_ops = {
	RUNTIME_PM_OPS(cod3026x_runtime_suspend, cod3026x_runtime_resume, NULL)
};

static int cod3026x_i2c_probe(struct i2c_client *i2c)
{
	struct device *dev = &i2c->dev;
	struct cod3026x *cod;
	int ret;

	cod = devm_kzalloc(dev, sizeof(*cod), GFP_KERNEL);
	if (!cod)
		return -ENOMEM;

	cod->dev = dev;
	cod->irq = i2c->irq;
	i2c_set_clientdata(i2c, cod);

	ret = devm_regulator_get_enable(dev, "vdd");
	if (ret)
		return dev_err_probe(dev, ret, "no supply\n");

	cod->regmap = devm_regmap_init_i2c(i2c, &cod3026x_regmap);
	if (IS_ERR(cod->regmap))
		return PTR_ERR(cod->regmap);
	regcache_cache_only(cod->regmap, true);

	ret = devm_pm_runtime_enable(dev);
	if (ret)
		return ret;

	return devm_snd_soc_register_component(dev, &cod3026x_component,
					       &cod3026x_dai, 1);
}

static const struct of_device_id cod3026x_of_match[] = {
	{ .compatible = "samsung,cod3026x" },
	{ }
};
MODULE_DEVICE_TABLE(of, cod3026x_of_match);

static const struct i2c_device_id cod3026x_i2c_id[] = {
	{ "cod3026x" },
	{ }
};
MODULE_DEVICE_TABLE(i2c, cod3026x_i2c_id);

static struct i2c_driver cod3026x_i2c_driver = {
	.driver = {
		.name = "cod3026x",
		.of_match_table = cod3026x_of_match,
		.pm = pm_ptr(&cod3026x_pm_ops),
	},
	.probe = cod3026x_i2c_probe,
	.id_table = cod3026x_i2c_id,
};
module_i2c_driver(cod3026x_i2c_driver);

MODULE_DESCRIPTION("Samsung COD3026X audio codec driver");
MODULE_LICENSE("GPL");
