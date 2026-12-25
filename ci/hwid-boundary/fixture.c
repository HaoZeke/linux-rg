// SPDX-License-Identifier: GPL-2.0-only
/*
 * A powercap zone with a constant power and energy. A virtual machine has no
 * RAPL, so nothing else in the guest makes these files.
 */
#include <linux/err.h>
#include <linux/module.h>
#include <linux/powercap.h>

static struct powercap_control_type *type;
static struct powercap_zone zone;

static int get_power(struct powercap_zone *pcz, u64 *value)
{
	*value = 4200000;
	return 0;
}

static int get_energy(struct powercap_zone *pcz, u64 *value)
{
	*value = 777;
	return 0;
}

static int get_max(struct powercap_zone *pcz, u64 *value)
{
	*value = 65000000;
	return 0;
}

/* A zone without constraints needs these four all the same. */
static int get_limit(struct powercap_zone *pcz, int id, u64 *value)
{
	return -ENODATA;
}

static int set_limit(struct powercap_zone *pcz, int id, u64 value)
{
	return -EPERM;
}

static int release(struct powercap_zone *pcz)
{
	return 0;
}

static const struct powercap_zone_ops ops = {
	.get_power_uw = get_power,
	.get_max_power_range_uw = get_max,
	.get_energy_uj = get_energy,
	.get_max_energy_range_uj = get_max,
	.release = release,
};

static const struct powercap_zone_constraint_ops limits = {
	.get_power_limit_uw = get_limit,
	.set_power_limit_uw = set_limit,
	.get_time_window_us = get_limit,
	.set_time_window_us = set_limit,
};

static int __init fixture_init(void)
{
	struct powercap_zone *ret;

	type = powercap_register_control_type(NULL, "rg-fixture", NULL);
	if (IS_ERR(type))
		return PTR_ERR(type);
	ret = powercap_register_zone(&zone, type, "package", NULL, &ops, 0,
				     &limits);
	if (IS_ERR(ret)) {
		powercap_unregister_control_type(type);
		return PTR_ERR(ret);
	}
	return 0;
}

static void __exit fixture_exit(void)
{
	powercap_unregister_zone(type, &zone);
	powercap_unregister_control_type(type);
}

module_init(fixture_init);
module_exit(fixture_exit);
MODULE_DESCRIPTION("A powercap zone with constant values");
MODULE_LICENSE("GPL");
