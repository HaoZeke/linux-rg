// SPDX-License-Identifier: GPL-2.0-only
#include <linux/cache.h>
#include <linux/init.h>
#include <linux/printk.h>
#include <net/dst.h>

static int __init dst_line_probe_init(void)
{
	unsigned long t_off = offsetof(struct dst_entry, tclassid);
	unsigned long r_off = offsetof(struct dst_entry, __rcuref);
	unsigned int line = L1_CACHE_BYTES;

	pr_err("dst_line_probe sizeof=%zu tclassid=%lu __rcuref=%lu t_line=%lu r_line=%lu same=%u cache=%u\n",
	       sizeof(struct dst_entry), t_off, r_off, t_off / line, r_off / line,
	       (t_off / line) == (r_off / line), line);
	return 0;
}
late_initcall(dst_line_probe_init);
