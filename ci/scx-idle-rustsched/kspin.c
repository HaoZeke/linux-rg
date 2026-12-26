// SPDX-License-Identifier: GPL-2.0
/*
 * Minimal CPU-bound kthread regression test for SCX_OPS_ENQ_LAST / SCX_ENQ_LAST.
 *
 * Binds one PF_KTHREAD to @cpu and runs @reps bursts of @ms milliseconds each
 * (exceeding scx_rg_seat's 2 ms slice) while calling cond_resched(). Under a
 * broken SCX_ENQ_LAST handler, the kthread gets parked in a global DSQ when
 * its slice expires alone on @cpu and triggers a sched_ext watchdog stall.
 */
#include <linux/delay.h>
#include <linux/kthread.h>
#include <linux/module.h>

static int cpu = 3;
static int ms = 10;
static int reps = 15;
static int done;
static int completed;
static unsigned long max_stall_ms;

module_param(cpu, int, 0444);
module_param(ms, int, 0444);
module_param(reps, int, 0444);
module_param(done, int, 0444);
module_param(completed, int, 0444);
module_param(max_stall_ms, ulong, 0444);

static struct task_struct *kspin_task;

static int kspin_fn(void *data)
{
	u64 maxgap = 0;
	int r;

	for (r = 0; r < reps && !kthread_should_stop(); r++) {
		u64 start = ktime_get_ns();
		u64 last = start;
		u64 now;

		do {
			cond_resched();
			now = ktime_get_ns();
			if (now - last > maxgap)
				maxgap = now - last;
			last = now;
		} while (now - start < (u64)ms * 1000000ULL &&
			 !kthread_should_stop());

		completed = r + 1;
		msleep(20);
	}

	max_stall_ms = (unsigned long)(maxgap / 1000000ULL);
	pr_info("kspin: completed=%d/%d burst_ms=%d cpu=%d max_stall_ms=%lu\n",
		completed, reps, ms, cpu, max_stall_ms);
	done = 1;

	while (!kthread_should_stop())
		msleep(20);
	return 0;
}

static int __init kspin_init(void)
{
	done = 0;
	completed = 0;
	max_stall_ms = 0;

	kspin_task = kthread_create(kspin_fn, NULL, "rg_kspin");
	if (IS_ERR(kspin_task))
		return PTR_ERR(kspin_task);
	if (cpu >= 0)
		kthread_bind(kspin_task, cpu);
	wake_up_process(kspin_task);
	return 0;
}

static void __exit kspin_exit(void)
{
	if (kspin_task)
		kthread_stop(kspin_task);
}

module_init(kspin_init);
module_exit(kspin_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Bound kthread burst probe for scx_rg_seat");
