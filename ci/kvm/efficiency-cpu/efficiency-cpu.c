// SPDX-License-Identifier: GPL-2.0-only
/*
 * Gives one CPU of a test guest the type of an efficiency core. Hosted
 * runners have no hybrid processor, and KVM reads the type from cpu_data().
 */
#include <linux/module.h>
#include <linux/smp.h>
#include <asm/processor.h>

static int cpu = -1;
module_param(cpu, int, 0444);

static enum x86_topology_cpu_type saved;

static int __init efficiency_cpu_init(void)
{
	if (cpu < 0 || cpu >= nr_cpu_ids || !cpu_online(cpu))
		return -EINVAL;
	saved = cpu_data(cpu).topo.cpu_type;
	cpu_data(cpu).topo.cpu_type = TOPO_CPU_TYPE_EFFICIENCY;
	return 0;
}

static void __exit efficiency_cpu_exit(void)
{
	cpu_data(cpu).topo.cpu_type = saved;
}

module_init(efficiency_cpu_init);
module_exit(efficiency_cpu_exit);
MODULE_DESCRIPTION("Mark one CPU as an efficiency core");
MODULE_LICENSE("GPL");
