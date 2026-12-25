// SPDX-License-Identifier: GPL-2.0
/*
 * Calls rg_lease_active() the way a security module would.
 *
 *   echo "CGROUP_ID CAP_BIT" >/sys/module/lease_probe/parameters/query
 *   cat /sys/module/lease_probe/parameters/query
 *
 * A read asks twice and prints both answers, first from the reading process
 * and then from a hard interrupt.
 */
#include <linux/irq_work.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/moduleparam.h>
#include <linux/rg_lease.h>

static u64 cgroup_id;
static u32 cap_bit;
static bool answer_in_irq;

static void ask_in_irq(struct irq_work *work)
{
	answer_in_irq = rg_lease_active(cgroup_id, cap_bit);
}

/*
 * Not IRQ_WORK_INIT_HARD: rg_lease_active() takes a spinlock_t, which sleeps
 * on PREEMPT_RT, and lockdep refuses it there on any kernel.
 */
static struct irq_work irq_query = IRQ_WORK_INIT(ask_in_irq);

/* The parameter lock of the module covers both callbacks. */
static int query_set(const char *val, const struct kernel_param *kp)
{
	u64 id;
	u32 bit;

	if (sscanf(val, "%llu %u", &id, &bit) != 2)
		return -EINVAL;
	cgroup_id = id;
	cap_bit = bit;
	return 0;
}

static int query_get(char *buffer, const struct kernel_param *kp)
{
	bool answer = rg_lease_active(cgroup_id, cap_bit);

	irq_work_queue(&irq_query);
	irq_work_sync(&irq_query);
	return sysfs_emit(buffer, "%d %d\n", answer, answer_in_irq);
}

static const struct kernel_param_ops query_ops = {
	.set = query_set,
	.get = query_get,
};
module_param_cb(query, &query_ops, NULL, 0600);
MODULE_PARM_DESC(query, "cgroup id and capability bit to ask about");

static int __init lease_probe_init(void)
{
	return 0;
}
module_init(lease_probe_init);

static void __exit lease_probe_exit(void)
{
	irq_work_sync(&irq_query);
}
module_exit(lease_probe_exit);

MODULE_DESCRIPTION("Asks rg_lease_active() from C");
MODULE_LICENSE("GPL");
