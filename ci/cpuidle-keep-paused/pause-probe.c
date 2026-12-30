// SPDX-License-Identifier: GPL-2.0
/*
 * Guest probe for the cpuidle pause fix. The series patch does not ship
 * this file. run.sh copies it into drivers/cpuidle/ before the build.
 *
 * It calls cpuidle_pause(), then the cpuidle_pause_and_lock() and
 * cpuidle_resume_and_unlock() bracket that acpi_processor_hotplug() uses,
 * and reads the handler through cpuidle_not_available(). A second
 * cpuidle_pause() puts the handler back down so a CPU online that follows
 * also runs while cpuidle is paused. cpuidle_resume() is the call that
 * clears the pause.
 */
#include <linux/cpu.h>
#include <linux/cpuidle.h>
#include <linux/cpumask.h>
#include <linux/errno.h>
#include <linux/init.h>
#include <linux/irqflags.h>
#include <linux/kernel.h>
#include <linux/kobject.h>
#include <linux/printk.h>
#include <linux/smp.h>
#include <linux/string.h>
#include <linux/sysfs.h>

static char result[768] = "cpuidle-keep-paused: result kernel=missing pending=1";
static const char *kernel_kind = "missing";

static int pause_enter(struct cpuidle_device *dev,
			struct cpuidle_driver *drv, int index)
{
	if (!dev || !drv)
		return index;
	safe_halt();
	raw_local_irq_disable();
	return index;
}

static struct cpuidle_driver fallback_drv = {
	.name = "pause-probe",
	.states = {
		{
			.name = "C1",
			.desc = "halt",
			.exit_latency_ns = 1000,
			.target_residency_ns = 1000,
			.exit_latency = 1,
			.target_residency = 1,
			.enter = pause_enter,
		},
	},
	.state_count = 1,
};

static struct {
	char driver[CPUIDLE_NAME_LEN];
	int fallback;
	int enabled;
	int after_pause;
	int after_nested;
	int after_repause;
	int after_hotplug;
	int after_resume;
	int hotplug_down;
	int hotplug_up;
	int saw_pause;
} st = {
	.enabled = -1,
	.after_pause = -1,
	.after_nested = -1,
	.after_repause = -1,
	.after_hotplug = -1,
	.after_resume = -1,
	.hotplug_down = -1,
	.hotplug_up = -1,
};

static void read_kind(void)
{
	const char *key = "pause_probe.kernel=";
	const char *p;

	p = strstr(saved_command_line, key);
	if (!p)
		return;
	p += strlen(key);
	if (!strncmp(p, "old", 3) && (p[3] == ' ' || p[3] == '\0'))
		kernel_kind = "old";
	else if (!strncmp(p, "new", 3) && (p[3] == ' ' || p[3] == '\0'))
		kernel_kind = "new";
}

static void fill(void)
{
	scnprintf(result, sizeof(result),
		  "cpuidle-keep-paused: result kernel=%s driver=%s fallback=%d enabled=%d after_pause=%d after_nested=%d after_repause=%d after_hotplug=%d after_resume=%d hotplug_down=%d hotplug_up=%d cpus=%d",
		  kernel_kind,
		  st.driver[0] ? st.driver : "none",
		  st.fallback, st.enabled, st.after_pause, st.after_nested,
		  st.after_repause, st.after_hotplug, st.after_resume,
		  st.hotplug_down, st.hotplug_up, num_online_cpus());
}

static int handler_installed(void)
{
	struct cpuidle_device *dev;
	struct cpuidle_driver *drv;
	unsigned int cpu;
	int installed;

	cpu = get_cpu();
	dev = per_cpu(cpuidle_devices, cpu);
	drv = dev ? cpuidle_get_cpu_driver(dev) : NULL;
	if (!dev || !drv || !dev->enabled)
		installed = -1;
	else
		installed = cpuidle_not_available(drv, dev) ? 0 : 1;
	put_cpu();
	return installed;
}

static int count_enabled(void)
{
	int cpu, n = 0;

	cpus_read_lock();
	for_each_online_cpu(cpu) {
		struct cpuidle_device *dev = per_cpu(cpuidle_devices, cpu);

		if (dev && dev->enabled)
			n++;
	}
	cpus_read_unlock();
	return n;
}

static int ensure_driver(void)
{
	struct cpuidle_driver *drv;
	int ret;

	drv = cpuidle_get_driver();
	if (!drv) {
		ret = cpuidle_register(&fallback_drv, NULL);
		if (ret) {
			pr_err("cpuidle-keep-paused: fallback register: %d\n", ret);
			return ret;
		}
		st.fallback = 1;
		drv = cpuidle_get_driver();
	}
	if (!drv || !drv->name)
		return -ENODEV;
	strscpy(st.driver, drv->name, sizeof(st.driver));
	return 0;
}

static int exercise(void)
{
	int ret;

	read_kind();
	ret = ensure_driver();
	if (ret) {
		pr_err("cpuidle-keep-paused: no driver: %d\n", ret);
		return ret;
	}
	st.enabled = count_enabled();
	if (st.enabled < 1) {
		pr_err("cpuidle-keep-paused: driver %s has no enabled device\n",
		       st.driver);
		return -ENODEV;
	}

	cpuidle_pause();
	st.after_pause = handler_installed();

	cpuidle_pause_and_lock();
	cpuidle_resume_and_unlock();
	st.after_nested = handler_installed();

	/*
	 * pause_and_lock/resume_and_unlock on an unpatched kernel installs
	 * the handler again. Pause a second time so the CPU online that
	 * follows also runs with the handler down.
	 */
	cpuidle_pause();
	st.after_repause = handler_installed();
	st.saw_pause = 1;
	fill();
	return 0;
}

static int note_hotplug(int down, int up)
{
	if (!st.saw_pause)
		return -EINVAL;
	st.hotplug_down = down;
	st.hotplug_up = up;
	st.after_hotplug = handler_installed();
	fill();
	return 0;
}

static int do_resume(void)
{
	if (!st.saw_pause)
		return -EINVAL;
	cpuidle_resume();
	st.after_resume = handler_installed();
	fill();
	return 0;
}

static ssize_t run_store(struct kobject *kobj, struct kobj_attribute *attr,
			  const char *buf, size_t count)
{
	char cmd[32];
	int a = -1, b = -1, n, ret;

	(void)kobj;
	(void)attr;
	n = sscanf(buf, "%31s %d %d", cmd, &a, &b);
	if (n < 1)
		return -EINVAL;
	if (!strcmp(cmd, "exercise"))
		ret = exercise();
	else if (!strcmp(cmd, "hotplug")) {
		if (n < 3)
			return -EINVAL;
		ret = note_hotplug(a, b);
	} else if (!strcmp(cmd, "resume"))
		ret = do_resume();
	else
		return -EINVAL;
	return ret ? ret : count;
}

static ssize_t run_show(struct kobject *kobj, struct kobj_attribute *attr,
			 char *buf)
{
	(void)kobj;
	(void)attr;
	return sysfs_emit(buf, "%s\n", result);
}

static struct kobj_attribute run_attr = __ATTR(run, 0644, run_show, run_store);

static struct attribute *probe_attrs[] = {
	&run_attr.attr,
	NULL,
};

static const struct attribute_group probe_group = {
	.attrs = probe_attrs,
};

static int __init pause_probe_init(void)
{
	struct kobject *kobj;
	int ret;

	kobj = kobject_create_and_add("cpuidle_keep_paused", kernel_kobj);
	if (!kobj)
		return -ENOMEM;
	ret = sysfs_create_group(kobj, &probe_group);
	if (ret)
		kobject_put(kobj);
	return ret;
}
late_initcall(pause_probe_init);
