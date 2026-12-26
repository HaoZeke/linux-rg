// SPDX-License-Identifier: GPL-2.0
/*
 * Regions of device memory that have a size and no device. A process that
 * writes "vram 64M" to /dev/mock-dmem allocates 64 MiB of mock/vram for its
 * cgroup, and the result of dmem_cgroup_try_charge() is what the write returns.
 * "free" gives back all allocations.
 *
 * mock/vram refuses what it has no room for. mock/ttm is a region of a driver
 * that evicts buffers.
 */

#include <linux/cgroup_dmem.h>
#include <linux/kernel.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/uaccess.h>

struct allocation {
	struct list_head link;
	struct dmem_cgroup_pool_state *pool;
	u64 size;
};

static struct dmem_cgroup_region *vram, *ttm;
static LIST_HEAD(allocations);
static DEFINE_MUTEX(lock);

static int mock_dmem_alloc(struct dmem_cgroup_region *region, u64 size)
{
	struct dmem_cgroup_pool_state *limit = NULL;
	struct allocation *new;
	int ret;

	new = kzalloc(sizeof(*new), GFP_KERNEL);
	if (!new)
		return -ENOMEM;

	new->size = size;
	ret = dmem_cgroup_try_charge(region, size, &new->pool, &limit);
	dmem_cgroup_pool_state_put(limit);
	if (ret) {
		kfree(new);
		return ret;
	}

	list_add(&new->link, &allocations);
	return 0;
}

static void mock_dmem_free(void)
{
	struct allocation *a, *next;

	list_for_each_entry_safe(a, next, &allocations, link) {
		dmem_cgroup_uncharge(a->pool, a->size);
		list_del(&a->link);
		kfree(a);
	}
}

static ssize_t mock_dmem_write(struct file *file, const char __user *ubuf,
			       size_t len, loff_t *pos)
{
	char buf[32], *size;
	int ret = 0;

	if (len >= sizeof(buf))
		return -EINVAL;
	if (copy_from_user(buf, ubuf, len))
		return -EFAULT;
	buf[len] = '\0';

	guard(mutex)(&lock);

	if (!strcmp(strim(buf), "free"))
		mock_dmem_free();
	else if ((size = strstarts(buf, "vram ") ? buf + 5 : NULL))
		ret = mock_dmem_alloc(vram, memparse(size, NULL));
	else if ((size = strstarts(buf, "ttm ") ? buf + 4 : NULL))
		ret = mock_dmem_alloc(ttm, memparse(size, NULL));
	else
		ret = -EINVAL;

	return ret ?: len;
}

static const struct file_operations mock_dmem_fops = {
	.owner = THIS_MODULE,
	.write = mock_dmem_write,
};

static struct miscdevice mock_dmem_dev = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "mock-dmem",
	.fops = &mock_dmem_fops,
};

static int __init mock_dmem_init(void)
{
	struct dmem_cgroup_init init = { .size = SZ_256M };
	int ret;

	vram = dmem_cgroup_register_region(&init, "mock/vram");
	if (IS_ERR(vram))
		return PTR_ERR(vram);

#ifdef HAVE_EVICTABLE
	init.evictable = true;
#endif
	ttm = dmem_cgroup_register_region(&init, "mock/ttm");
	if (IS_ERR(ttm)) {
		ret = PTR_ERR(ttm);
		goto unregister_vram;
	}

	ret = misc_register(&mock_dmem_dev);
	if (ret)
		goto unregister_ttm;

	return 0;

unregister_ttm:
	dmem_cgroup_unregister_region(ttm);
unregister_vram:
	dmem_cgroup_unregister_region(vram);
	return ret;
}
module_init(mock_dmem_init);

static void __exit mock_dmem_exit(void)
{
	misc_deregister(&mock_dmem_dev);
	mock_dmem_free();
	dmem_cgroup_unregister_region(ttm);
	dmem_cgroup_unregister_region(vram);
}
module_exit(mock_dmem_exit);

MODULE_DESCRIPTION("Regions of device memory without a device");
MODULE_LICENSE("GPL");
