// SPDX-License-Identifier: GPL-2.0-only
/*
 * Sound card of the Samsung Galaxy J5 (2017): Exynos 7870 I2S0, the SoC's
 * audio mixer (s1402x) and the COD3026X codec behind it.
 *
 * Clocks as in Samsung's universal7870-cod3026.c, at 48 kHz: root clock 512
 * and bit clock 32 times the rate, with the SoC as the clock provider. The
 * structure follows gtaxl_rt5659.c, the Galaxy Tab A 10.1's card.
 *
 * The loudspeaker's amplifier (NXP TFA989x) listens on the codec's data line;
 * Samsung's second I2S only records from it. Optional: "speaker-amp".
 */

#include <linux/device.h>
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/pm_runtime.h>
#include <sound/jack.h>
#include <sound/pcm_params.h>
#include <sound/soc.h>

#include "i2s.h"

#define J5_RFS	512
#define J5_BFS	32

static struct snd_soc_jack j5_jack;

static struct snd_soc_jack_pin j5_jack_pins[] = {
	{ .pin = "Headphones", .mask = SND_JACK_HEADPHONE },
	{ .pin = "Headset Mic", .mask = SND_JACK_MICROPHONE },
	{ .pin = "Earpiece", .mask = SND_JACK_HEADPHONE, .invert = 1 },
	/* last: left out without the amplifier */
	{ .pin = "Speaker", .mask = SND_JACK_HEADPHONE, .invert = 1 },
};

static int j5_hw_params(struct snd_pcm_substream *substream,
			struct snd_pcm_hw_params *params)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct snd_soc_dai *cpu = snd_soc_rtd_to_cpu(rtd, 0);
	struct snd_soc_dai *mixer = snd_soc_rtd_to_codec(rtd, 0);
	int ret;

	if (params_rate(params) != 48000)
		return -EINVAL;

	/* the root clock from the audio PLL: the default one is off by 2 % */
	ret = snd_soc_dai_set_sysclk(cpu, SAMSUNG_I2S_RCLKSRC_1, 0,
				     SND_SOC_CLOCK_IN);
	if (ret < 0)
		return ret;

	ret = snd_soc_dai_set_sysclk(cpu, SAMSUNG_I2S_CDCLK, J5_RFS,
				     SND_SOC_CLOCK_OUT);
	if (ret < 0)
		return ret;

	ret = snd_soc_dai_set_sysclk(cpu, SAMSUNG_I2S_OPCLK, 0,
				     SAMSUNG_I2S_OPCLK_CDCLK_OUT);
	if (ret < 0)
		return ret;

	ret = snd_soc_dai_set_clkdiv(cpu, SAMSUNG_I2S_DIV_BCLK, J5_BFS);
	if (ret < 0)
		return ret;

	return snd_soc_dai_set_bclk_ratio(mixer, J5_BFS);
}

static const struct snd_soc_ops j5_ops = {
	.hw_params = j5_hw_params,
};

static const struct snd_kcontrol_new j5_speaker_controls[] = {
	SOC_DAPM_PIN_SWITCH("Speaker"),
};

static const struct snd_soc_dapm_widget j5_speaker_widgets[] = {
	SND_SOC_DAPM_SPK("Speaker", NULL),
};

static const struct snd_soc_dapm_route j5_speaker_routes[] = {
	{ "Speaker", NULL, "OUT" },
};

static int j5_add_speaker(struct snd_soc_card *card)
{
	struct snd_soc_dapm_context *dapm = snd_soc_card_to_dapm(card);
	int ret;

	ret = snd_soc_dapm_new_controls(dapm, j5_speaker_widgets,
					ARRAY_SIZE(j5_speaker_widgets));
	if (ret)
		return ret;

	ret = snd_soc_dapm_add_routes(dapm, j5_speaker_routes,
				      ARRAY_SIZE(j5_speaker_routes));
	if (ret)
		return ret;

	return snd_soc_add_card_controls(card, j5_speaker_controls,
					 ARRAY_SIZE(j5_speaker_controls));
}

static int j5_init(struct snd_soc_pcm_runtime *rtd)
{
	struct snd_soc_component *codec = snd_soc_rtd_to_codec(rtd, 1)->component;
	bool speaker = rtd->dai_link->num_codecs > 2;
	int ret;

	if (speaker) {
		ret = j5_add_speaker(rtd->card);
		if (ret)
			return ret;
	}

	ret = snd_soc_card_jack_new_pins(rtd->card, "Headphone Jack",
					 SND_JACK_HEADSET, &j5_jack, j5_jack_pins,
					 ARRAY_SIZE(j5_jack_pins) - !speaker);
	if (ret)
		return ret;

	/* sound works without it, only the socket goes unnoticed */
	ret = snd_soc_component_set_jack(codec, &j5_jack, NULL);
	if (ret)
		dev_warn(rtd->dev, "no headphone detection: %d\n", ret);

	return 0;
}

static const struct snd_kcontrol_new j5_controls[] = {
	SOC_DAPM_PIN_SWITCH("Headphones"),
	SOC_DAPM_PIN_SWITCH("Earpiece"),
	SOC_DAPM_PIN_SWITCH("Main Mic"),
	SOC_DAPM_PIN_SWITCH("Headset Mic"),
};

static const struct snd_soc_dapm_widget j5_widgets[] = {
	SND_SOC_DAPM_HP("Headphones", NULL),
	SND_SOC_DAPM_SPK("Earpiece", NULL),
	SND_SOC_DAPM_MIC("Main Mic", NULL),
	SND_SOC_DAPM_MIC("Headset Mic", NULL),
};

static const struct snd_soc_dapm_route j5_routes[] = {
	{ "Headphones", NULL, "HPOUT" },
	{ "Earpiece", NULL, "EPOUT" },
	{ "Main Mic", NULL, "MICBIAS1" },
	{ "IN1", NULL, "Main Mic" },
	{ "Headset Mic", NULL, "MICBIAS2" },
	{ "IN3", NULL, "Headset Mic" },
};

SND_SOC_DAILINK_DEFS(aif,
	DAILINK_COMP_ARRAY(COMP_EMPTY()),
	DAILINK_COMP_ARRAY(COMP_CODEC(NULL, "AP0"),
			   COMP_CODEC(NULL, "cod3026x-aif"),
			   COMP_CODEC(NULL, "tfa989x-hifi")),
	DAILINK_COMP_ARRAY(COMP_EMPTY()));

static struct snd_soc_dai_link j5_link = {
	.name = "COD3026X",
	.stream_name = "HiFi",
	.ops = &j5_ops,
	.init = j5_init,
	.dai_fmt = SND_SOC_DAIFMT_I2S | SND_SOC_DAIFMT_NB_NF |
		   SND_SOC_DAIFMT_CBC_CFC,
	SND_SOC_DAILINK_REG(aif),
};

static struct snd_soc_card j5_card = {
	.name = "j5y17lte",
	.owner = THIS_MODULE,
	.dai_link = &j5_link,
	.num_links = 1,
	.controls = j5_controls,
	.num_controls = ARRAY_SIZE(j5_controls),
	.dapm_widgets = j5_widgets,
	.num_dapm_widgets = ARRAY_SIZE(j5_widgets),
	.dapm_routes = j5_routes,
	.num_dapm_routes = ARRAY_SIZE(j5_routes),
	.fully_routed = true,
};

static void j5_put_node(void *node)
{
	of_node_put(node);
}

static void j5_put_device(void *dev)
{
	put_device(dev);
}

static void j5_del_link(void *link)
{
	device_link_del(link);
}

static struct device_node *j5_node(struct device *dev, const char *name)
{
	struct device_node *node = of_parse_phandle(dev->of_node, name, 0);
	int ret;

	if (!node)
		return ERR_PTR(dev_err_probe(dev, -EINVAL, "no %s\n", name));

	ret = devm_add_action_or_reset(dev, j5_put_node, node);

	return ret ? ERR_PTR(ret) : node;
}

static int j5_probe(struct platform_device *pdev)
{
	struct device_node *cpu, *mixer, *codec, *amp = NULL;
	struct device *dev = &pdev->dev;
	struct platform_device *mixer_pdev;
	struct i2c_client *codec_i2c;
	struct device_link *link;
	int ret;

	cpu = j5_node(dev, "i2s-controller");
	if (IS_ERR(cpu))
		return PTR_ERR(cpu);
	mixer = j5_node(dev, "audio-mixer");
	if (IS_ERR(mixer))
		return PTR_ERR(mixer);
	codec = j5_node(dev, "audio-codec");
	if (IS_ERR(codec))
		return PTR_ERR(codec);

	if (of_property_present(dev->of_node, "speaker-amp")) {
		amp = j5_node(dev, "speaker-amp");
		if (IS_ERR(amp))
			return PTR_ERR(amp);
	}

	mixer_pdev = of_find_device_by_node(mixer);
	if (!mixer_pdev)
		return -EPROBE_DEFER;
	ret = devm_add_action_or_reset(dev, j5_put_device, &mixer_pdev->dev);
	if (ret)
		return ret;

	codec_i2c = of_find_i2c_device_by_node(codec);
	if (!codec_i2c)
		return -EPROBE_DEFER;
	ret = devm_add_action_or_reset(dev, j5_put_device, &codec_i2c->dev);
	if (ret)
		return ret;

	if (!device_is_bound(&mixer_pdev->dev) || !device_is_bound(&codec_i2c->dev))
		return -EPROBE_DEFER;

	/* The mixer makes the codec's clock: awake whenever the codec is */
	link = device_link_add(&codec_i2c->dev, &mixer_pdev->dev,
			       DL_FLAG_STATELESS | DL_FLAG_PM_RUNTIME);
	if (!link)
		return -ENODEV;
	ret = devm_add_action_or_reset(dev, j5_del_link, link);
	if (ret)
		return ret;

	j5_link.cpus->of_node = cpu;
	j5_link.platforms->of_node = cpu;
	j5_link.codecs[0].of_node = mixer;
	j5_link.codecs[1].of_node = codec;
	j5_link.codecs[2].of_node = amp;
	j5_link.num_codecs = amp ? 3 : 2;
	j5_card.dev = dev;

	ret = devm_snd_soc_register_card(dev, &j5_card);
	if (ret)
		return dev_err_probe(dev, ret, "failed to register the card\n");

	return 0;
}

static const struct of_device_id j5_of_match[] = {
	{ .compatible = "samsung,j5y17lte-sound" },
	{ }
};
MODULE_DEVICE_TABLE(of, j5_of_match);

static struct platform_driver j5_driver = {
	.driver = {
		.name = "j5y17lte-sound",
		.of_match_table = j5_of_match,
		.pm = &snd_soc_pm_ops,
	},
	.probe = j5_probe,
};
module_platform_driver(j5_driver);

MODULE_DESCRIPTION("Samsung Galaxy J5 (2017) sound card");
MODULE_LICENSE("GPL");
