// SPDX-License-Identifier: GPL-2.0-only
/*
 * Sysfs nodes for the sandbox guest. A virtual machine has none of the
 * sensors the fence names, so this module makes them: an IIO device, a
 * tripless thermal zone, and a cpufreq driver when the guest has none.
 *
 * IIO registers a write method beside each channel read, so the voltage is
 * mode 0644. The sensors are 0600. Unbinding and binding the platform device
 * creates them again.
 */
#include <linux/cpufreq.h>
#include <linux/err.h>
#include <linux/iio/iio.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/thermal.h>

static int rg_read_raw(struct iio_dev *indio_dev, struct iio_chan_spec const *chan,
		       int *val, int *val2, long mask)
{
	if (mask != IIO_CHAN_INFO_RAW && mask != IIO_CHAN_INFO_PROCESSED)
		return -EINVAL;
	*val = 1;
	return IIO_VAL_INT;
}

static const struct iio_info rg_iio_info = {
	.read_raw = rg_read_raw,
};

static const struct iio_chan_spec rg_channels[] = {
	{
		.type = IIO_ACCEL,
		.modified = 1,
		.channel2 = IIO_MOD_X,
		.info_mask_separate = BIT(IIO_CHAN_INFO_RAW),
	},
	{
		.type = IIO_ANGL_VEL,
		.modified = 1,
		.channel2 = IIO_MOD_X,
		.info_mask_separate = BIT(IIO_CHAN_INFO_RAW),
	},
	{
		.type = IIO_MAGN,
		.modified = 1,
		.channel2 = IIO_MOD_X,
		.info_mask_separate = BIT(IIO_CHAN_INFO_RAW),
	},
	{
		.type = IIO_PRESSURE,
		.info_mask_separate = BIT(IIO_CHAN_INFO_RAW),
	},
	{
		.type = IIO_PRESSURE,
		.indexed = 1,
		.channel = 0,
		.info_mask_separate = BIT(IIO_CHAN_INFO_RAW),
	},
	{
		.type = IIO_ACCEL,
		.indexed = 1,
		.modified = 1,
		.channel = 0,
		.channel2 = IIO_MOD_X,
		.info_mask_separate = BIT(IIO_CHAN_INFO_RAW),
	},
	{
		.type = IIO_LIGHT,
		.info_mask_separate = BIT(IIO_CHAN_INFO_PROCESSED),
	},
	{
		.type = IIO_LIGHT,
		.indexed = 1,
		.channel = 0,
		.info_mask_separate = BIT(IIO_CHAN_INFO_PROCESSED),
	},
	{
		.type = IIO_INTENSITY,
		.modified = 1,
		.channel2 = IIO_MOD_LIGHT_BOTH,
		.info_mask_separate = BIT(IIO_CHAN_INFO_RAW),
	},
	{
		.type = IIO_INTENSITY,
		.indexed = 1,
		.channel = 0,
		.info_mask_separate = BIT(IIO_CHAN_INFO_RAW),
	},
	{
		.type = IIO_VOLTAGE,
		.indexed = 1,
		.channel = 0,
		.info_mask_separate = BIT(IIO_CHAN_INFO_RAW),
	},
};

static int rg_iio_probe(struct platform_device *pdev)
{
	struct iio_dev *indio = iio_device_alloc(&pdev->dev, 0);
	int ret;

	if (!indio)
		return -ENOMEM;
	indio->name = "rg-sandbox";
	indio->info = &rg_iio_info;
	indio->channels = rg_channels;
	indio->num_channels = ARRAY_SIZE(rg_channels);
	indio->modes = INDIO_DIRECT_MODE;
	ret = iio_device_register(indio);
	if (ret) {
		iio_device_free(indio);
		return ret;
	}
	platform_set_drvdata(pdev, indio);
	return 0;
}

static void rg_iio_remove(struct platform_device *pdev)
{
	struct iio_dev *indio = platform_get_drvdata(pdev);

	if (!indio)
		return;
	iio_device_unregister(indio);
	iio_device_free(indio);
}

static struct platform_driver rg_iio_driver = {
	.probe = rg_iio_probe,
	.remove = rg_iio_remove,
	.driver = { .name = "rg-sandbox-fixture" },
};

static struct platform_device *rg_pdev;

static int rg_get_temp(struct thermal_zone_device *tz, int *temp)
{
	*temp = 30000;
	return 0;
}

static const struct thermal_zone_device_ops rg_tz_ops = {
	.get_temp = rg_get_temp,
};

static struct thermal_zone_device *rg_tz;

static struct cpufreq_frequency_table rg_freqs[] = {
	{ .frequency = 1000000 },
	{ .frequency = CPUFREQ_TABLE_END },
};

static int rg_cpufreq_init(struct cpufreq_policy *policy)
{
	/* The core validates and sorts the table after init returns. */
	policy->freq_table = rg_freqs;
	policy->cpuinfo.transition_latency = 1000;
	policy->cur = 1000000;
	return 0;
}

static int rg_cpufreq_target(struct cpufreq_policy *policy, unsigned int index)
{
	return 0;
}

static unsigned int rg_cpufreq_get(unsigned int cpu)
{
	return 1000000;
}

static struct cpufreq_driver rg_cpufreq = {
	.name = "rg-sandbox",
	.init = rg_cpufreq_init,
	.verify = cpufreq_generic_frequency_table_verify,
	.target_index = rg_cpufreq_target,
	.get = rg_cpufreq_get,
};

static bool rg_cpufreq_ours;

static void rg_cpufreq_stop(void)
{
	if (!rg_cpufreq_ours)
		return;
	cpufreq_unregister_driver(&rg_cpufreq);
	rg_cpufreq_ours = false;
}

static int rg_cpufreq_start(void)
{
	struct cpufreq_policy *existing = cpufreq_cpu_get(0);
	int ret;

	if (existing) {
		cpufreq_cpu_put(existing);
		pr_info("rg-sandbox: cpufreq already registered\n");
		return 0;
	}
	ret = cpufreq_register_driver(&rg_cpufreq);
	if (ret == -EEXIST) {
		pr_info("rg-sandbox: cpufreq already registered\n");
		return 0;
	}
	if (ret)
		return ret;
	rg_cpufreq_ours = true;
	return 0;
}

static int __init rg_init(void)
{
	int ret;

	ret = platform_driver_register(&rg_iio_driver);
	if (ret)
		return ret;
	rg_pdev = platform_device_register_simple("rg-sandbox-fixture", -1, NULL, 0);
	if (IS_ERR(rg_pdev)) {
		ret = PTR_ERR(rg_pdev);
		goto driver;
	}
	/* tzp NULL keeps the hwmon mirror. CONFIG_THERMAL_HWMON publishes temp1_input. */
	rg_tz = thermal_tripless_zone_device_register("rg-sandbox", NULL, &rg_tz_ops, NULL);
	if (IS_ERR(rg_tz)) {
		ret = PTR_ERR(rg_tz);
		goto device;
	}
	ret = rg_cpufreq_start();
	if (ret)
		goto thermal;
	return 0;
thermal:
	thermal_zone_device_unregister(rg_tz);
device:
	platform_device_unregister(rg_pdev);
driver:
	platform_driver_unregister(&rg_iio_driver);
	return ret;
}

static void __exit rg_exit(void)
{
	rg_cpufreq_stop();
	thermal_zone_device_unregister(rg_tz);
	platform_device_unregister(rg_pdev);
	platform_driver_unregister(&rg_iio_driver);
}

module_init(rg_init);
module_exit(rg_exit);
MODULE_DESCRIPTION("sysfs nodes for the linux-rg sandbox guest");
MODULE_LICENSE("GPL");
