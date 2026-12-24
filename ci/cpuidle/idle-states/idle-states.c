// SPDX-License-Identifier: GPL-2.0-only
/*
 * Idle states for a guest, which has none of its own to choose from.
 *
 * table=acpi has the states of the laptop on which the tick fix of TEO was
 * measured (1, 381 and 3144 us, from its firmware). intel_idle also asks the
 * firmware on Raptor Lake-P. table=adl is the table of intel_idle for Alder
 * Lake-L. Each state only halts the CPU. A guest shows which state a governor
 * selects and for how long the CPU stays in it, not what the state saves or how
 * long the CPU needs to leave it.
 */
#include <linux/cpuidle.h>
#include <linux/irqflags.h>
#include <linux/module.h>
#include <linux/sched/idle.h>
#include <linux/string.h>

static char *table = "acpi";
module_param(table, charp, 0444);
MODULE_PARM_DESC(table, "acpi or adl");

static __cpuidle int enter_state(struct cpuidle_device *dev,
				 struct cpuidle_driver *drv, int index)
{
	if (current_clr_polling_and_test())
		return index;
	raw_safe_halt();
	raw_local_irq_disable();
	return index;
}

#define STATE(_name, _latency, _residency) {		\
	.name = _name,					\
	.desc = "HLT",					\
	.exit_latency = _latency,			\
	.target_residency = _residency,			\
	.enter = enter_state,				\
}

/* cpuidle_poll_state_init() fills state 0. */
static struct cpuidle_driver acpi = {
	.name = "guest_acpi",
	.owner = THIS_MODULE,
	.states = {
		[1] = STATE("C1_ACPI", 1, 1),
		[2] = STATE("C2_ACPI", 127, 381),
		[3] = STATE("C3_ACPI", 1048, 3144),
	},
	.state_count = 4,
};

static struct cpuidle_driver adl = {
	.name = "guest_adl",
	.owner = THIS_MODULE,
	.states = {
		[1] = STATE("C1E", 2, 4),
		[2] = STATE("C6", 170, 500),
		[3] = STATE("C8", 200, 600),
		[4] = STATE("C10", 230, 700),
	},
	.state_count = 5,
};

/* There is no exit function: the states stay until the guest ends. */
static int __init states_init(void)
{
	struct cpuidle_driver *states;

	if (!strcmp(table, "acpi"))
		states = &acpi;
	else if (!strcmp(table, "adl"))
		states = &adl;
	else
		return -EINVAL;
	cpuidle_poll_state_init(states);
	return cpuidle_register(states, NULL);
}
module_init(states_init);

MODULE_DESCRIPTION("Idle states of a laptop for a guest");
MODULE_LICENSE("GPL");
