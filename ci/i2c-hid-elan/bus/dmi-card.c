// SPDX-License-Identifier: GPL-2.0-only
/*
 * A sound card of dummy components and no long name of its own. The ASoC core
 * then makes the long name from DMI strings, and /proc/asound/cards shows it
 * to every user.
 */
#include <linux/module.h>
#include <linux/platform_device.h>
#include <sound/soc.h>

SND_SOC_DAILINK_DEFS(dummy, DAILINK_COMP_ARRAY(COMP_DUMMY()),
		     DAILINK_COMP_ARRAY(COMP_DUMMY()),
		     DAILINK_COMP_ARRAY(COMP_DUMMY()));

static struct snd_soc_dai_link dmi_card_links[] = {
	{
		.name = "dummy",
		.stream_name = "dummy",
		SND_SOC_DAILINK_REG(dummy),
	},
};

static struct snd_soc_card dmi_card = {
	.name = "dmi-card",
	.owner = THIS_MODULE,
	.dai_link = dmi_card_links,
	.num_links = ARRAY_SIZE(dmi_card_links),
};

static int dmi_card_probe(struct platform_device *pdev)
{
	dmi_card.dev = &pdev->dev;
	return devm_snd_soc_register_card(&pdev->dev, &dmi_card);
}

static struct platform_driver dmi_card_driver = {
	.driver.name = "dmi-card",
	.probe = dmi_card_probe,
};

static struct platform_device *dmi_card_device;

static int __init dmi_card_init(void)
{
	int ret = platform_driver_register(&dmi_card_driver);

	if (ret)
		return ret;
	dmi_card_device = platform_device_register_simple("dmi-card", -1, NULL, 0);
	if (IS_ERR(dmi_card_device)) {
		platform_driver_unregister(&dmi_card_driver);
		return PTR_ERR(dmi_card_device);
	}
	return 0;
}
module_init(dmi_card_init);

static void __exit dmi_card_exit(void)
{
	platform_device_unregister(dmi_card_device);
	platform_driver_unregister(&dmi_card_driver);
}
module_exit(dmi_card_exit);

MODULE_DESCRIPTION("A sound card that the ASoC core names from DMI strings");
MODULE_LICENSE("GPL");
