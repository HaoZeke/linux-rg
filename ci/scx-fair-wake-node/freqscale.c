// SPDX-License-Identifier: GPL-2.0
/*
 * Tells the scheduler that each CPU runs at half of its highest frequency.
 * A virtual machine has no APERF and MPERF to measure it from.
 */
#include <linux/cpumask.h>
#include <linux/module.h>
#include <linux/sched/topology.h>

static void set_scale(unsigned long scale)
{
	int cpu;

	for_each_possible_cpu(cpu)
		per_cpu(arch_freq_scale, cpu) = scale;
}

static int __init freqscale_init(void)
{
	set_scale(SCHED_CAPACITY_SCALE / 2);
	return 0;
}

static void __exit freqscale_exit(void)
{
	set_scale(SCHED_CAPACITY_SCALE);
}

module_init(freqscale_init);
module_exit(freqscale_exit);
MODULE_DESCRIPTION("Half CPU frequency for the test of patch 0103");
MODULE_LICENSE("GPL");
