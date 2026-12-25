// SPDX-License-Identifier: GPL-2.0
/*
 * Uses and misuses slab objects for ci/slab-canary/run.sh. A write of the name
 * of a case to /sys/kernel/debug/slab-canary-test runs the case in the task
 * that writes. A case that ends in a BUG kills that task only, so the next
 * one still runs.
 *
 * The module uses nothing of the patch. It runs on a kernel without canaries
 * as well, and then says what a misuse did there.
 */
#include <linux/debugfs.h>
#include <linux/kthread.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/nodemask.h>
#include <linux/random.h>
#include <linux/rcupdate.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <linux/stackprotector.h>
#include <linux/uaccess.h>

#define say(fmt, ...) pr_notice("slab-canary: " fmt "\n", ##__VA_ARGS__)

#define SIZE		64
#define NR_BATCH	64
#define NR_RCU		200
#define NR_BULK		2048
#define NR_SLOTS	1024
#define STRESS_SECONDS	10
#define FILL		0x56

struct object {
	struct rcu_head rcu;
	u8 rest[SIZE - sizeof(struct rcu_head)];
};

static struct kmem_cache *cache_a, *cache_b, *cache_ctor, *cache_typesafe;
static struct dentry *file;

/* The compiler must not know the size of what it points to. */
static u8 *hide(void *p)
{
	OPTIMIZER_HIDE_VAR(p);
	return p;
}

/*
 * Allocate from cache_a until two objects are neighbors, and free the rest.
 * The bytes of both are FILL.
 */
static int get_neighbors(u8 **low, u8 **high)
{
	unsigned long best = ULONG_MAX;
	void *p[NR_BATCH];
	int i, j, l = 0, h = 0;

	for (i = 0; i < NR_BATCH; i++) {
		p[i] = kmem_cache_alloc(cache_a, GFP_KERNEL);
		if (!p[i]) {
			while (i--)
				kmem_cache_free(cache_a, p[i]);
			return -ENOMEM;
		}
		memset(p[i], FILL, SIZE);
	}
	for (i = 0; i < NR_BATCH; i++) {
		for (j = 0; j < NR_BATCH; j++) {
			if (p[j] > p[i] && p[j] - p[i] < best) {
				best = p[j] - p[i];
				l = i;
				h = j;
			}
		}
	}
	for (i = 0; i < NR_BATCH; i++) {
		if (i != l && i != h)
			kmem_cache_free(cache_a, p[i]);
	}
	*low = hide(p[l]);
	*high = hide(p[h]);
	say("two neighbors of %d bytes are %lu bytes apart", SIZE, best);
	return 0;
}

/* Print the word behind some objects, and what it has to do with its address. */
static int words(void)
{
	struct kmem_cache *caches[] = { cache_a, cache_b };
	unsigned long word[2][8], key[2][8];
	int c, i, j, distinct = 0, zero = 0, same_key = 0;
	void *p[2][8];

	for (c = 0; c < 2; c++) {
		for (i = 0; i < 8; i++) {
			unsigned long *behind;

			p[c][i] = kmem_cache_alloc(caches[c], GFP_KERNEL);
			if (!p[c][i])
				return -ENOMEM;
			memset(p[c][i], FILL, SIZE);
			behind = (unsigned long *)(hide(p[c][i]) + SIZE);
			word[c][i] = READ_ONCE(*behind);
			key[c][i] = (word[c][i] ^ swab((unsigned long)behind)) &
				    CANARY_MASK;
			say("cache %c, object %d: the word behind it is %016lx",
			    'A' + c, i, word[c][i]);
		}
	}
	for (i = 0; i < 16; i++) {
		unsigned long w = word[i / 8][i % 8];

		for (j = 0; j < i; j++) {
			if (word[j / 8][j % 8] == w)
				break;
		}
		distinct += j == i;
		zero += !(w & ~CANARY_MASK) && w;
		same_key += key[i / 8][i % 8] == key[i / 8][0];
	}
	say("of 16 words %d are distinct and %d are random with a first byte of zero",
	    distinct, zero);
	say("word ^ swab(address) is the number of its cache in %d of 16, and the caches have %s numbers",
	    same_key, key[0][0] == key[1][0] ? "equal" : "different");
	for (i = 0; i < 16; i++)
		kmem_cache_free(caches[i / 8], p[i / 8][i % 8]);
	return 0;
}

static int overflow(u8 value)
{
	u8 *low, *high;
	int err = get_neighbors(&low, &high);

	if (err)
		return err;

	say("writing the byte 0x%02x behind an object", value);
	WRITE_ONCE(low[SIZE], value);
	say("the first byte of its neighbor was 0x%02x and is 0x%02x", FILL,
	    READ_ONCE(high[0]));
	say("freeing the object");
	kmem_cache_free(cache_a, low);
	say("the free returned and noticed nothing");
	kmem_cache_free(cache_a, high);
	return 0;
}

/* The object is free when the overflow happens. The next user finds it. */
static int late_overflow(void)
{
	void *p[NR_BATCH];
	u8 *low, *high;
	int i, err = get_neighbors(&low, &high);

	if (err)
		return err;

	kmem_cache_free(cache_a, low);
	say("writing one byte behind a free object");
	WRITE_ONCE(low[SIZE], 'A');
	say("allocating %d objects", NR_BATCH);
	for (i = 0; i < NR_BATCH; i++)
		p[i] = kmem_cache_alloc(cache_a, GFP_KERNEL);
	say("the allocations returned and noticed nothing");
	for (i = 0; i < NR_BATCH; i++) {
		if (p[i])
			kmem_cache_free(cache_a, p[i]);
	}
	kmem_cache_free(cache_a, high);
	return 0;
}

static int usercopy(const char __user *from, size_t count)
{
	u8 *low, *high;
	int err = get_neighbors(&low, &high);

	if (err)
		return err;

	WRITE_ONCE(low[SIZE], 'A');
	say("copying from user space to an object with an overflow");
	if (copy_from_user(low, from, min_t(size_t, count, SIZE)))
		return -EFAULT;
	say("the copy returned and noticed nothing");
	kmem_cache_free(cache_a, low);
	kmem_cache_free(cache_a, high);
	return 0;
}

static int double_free(void)
{
	void *p[NR_BATCH];
	u8 *victim = hide(kmem_cache_alloc(cache_a, GFP_KERNEL));
	int i, hits = 0;

	if (!victim)
		return -ENOMEM;

	say("freeing an object twice");
	kmem_cache_free(cache_a, victim);
	kmem_cache_free(cache_a, victim);
	say("the second free returned");
	for (i = 0; i < NR_BATCH; i++) {
		p[i] = kmem_cache_alloc(cache_a, GFP_KERNEL);
		hits += p[i] == victim;
	}
	say("%d of the next %d allocations got that same object", hits, NR_BATCH);
	for (i = 0; i < NR_BATCH; i++) {
		if (p[i] && (p[i] != victim || --hits == 0))
			kmem_cache_free(cache_a, p[i]);
	}
	return 0;
}

static int free_page_as_object(void)
{
	struct page *page = alloc_page(GFP_KERNEL);

	if (!page)
		return -ENOMEM;

	say("kfree() of a page that is not in a slab");
	kfree(page_address(page));
	say("kfree() returned");
	__free_page(page);
	return 0;
}

static int free_to_wrong_cache(void)
{
	void *p = kmem_cache_alloc(cache_a, GFP_KERNEL);

	if (!p)
		return -ENOMEM;

	say("freeing an object of cache A to cache B");
	kmem_cache_free(cache_b, p);
	say("the free returned");
	return 0;
}

/*
 * A reader can still copy an object to user space after kfree_rcu(). The cache
 * is one of its own, because kmem_cache_destroy() waits for all of its objects.
 */
static int rcu(void)
{
	struct kmem_cache *s;
	struct object **p;
	int i;

	s = kmem_cache_create_usercopy("canary_test_readers", SIZE, 0, 0, 0,
				       SIZE, NULL);
	p = kcalloc(NR_RCU, sizeof(*p), GFP_KERNEL);
	if (!s || !p)
		return -ENOMEM;
	for (i = 0; i < NR_RCU; i++) {
		p[i] = kmem_cache_zalloc(s, GFP_KERNEL);
		if (!p[i])
			return -ENOMEM;
	}

	rcu_read_lock();
	for (i = 0; i < NR_RCU; i++) {
		struct object *o = p[i];

		kfree_rcu(o, rcu);
	}
	for (i = 0; i < NR_RCU; i++)
		check_object_size(p[i], READ_ONCE(i) % SIZE + 1, true);
	rcu_read_unlock();
	rcu_barrier();

	for (i = 0; i < NR_RCU; i++) {
		p[i] = kmem_cache_alloc(s, GFP_KERNEL);
		if (!p[i])
			return -ENOMEM;
	}
	kmem_cache_free_bulk(s, NR_RCU, (void **)p);
	kfree(p);
	kmem_cache_destroy(s);
	say("a reader used %d objects after kfree_rcu()", NR_RCU);
	return 0;
}

/*
 * The first objects of a bulk allocation come from a sheaf. When the page
 * allocator then fails they go back to their slabs.
 */
static int bulk_failure(void)
{
	void **p = kvcalloc(NR_BULK, sizeof(*p), GFP_KERNEL);
	bool failed;
	int i;

	if (!p)
		return -ENOMEM;
	for (i = 0; i < 16; i++)
		p[i] = kmem_cache_alloc(cache_b, GFP_KERNEL);
	for (i = 0; i < 16; i++) {
		if (p[i])
			kmem_cache_free(cache_b, p[i]);
	}

	current->make_it_fail = 1;
	failed = !kmem_cache_alloc_bulk(cache_b, GFP_KERNEL | __GFP_NOWARN,
					NR_BULK, p);
	current->make_it_fail = 0;
	if (!failed)
		kmem_cache_free_bulk(cache_b, NR_BULK, p);
	say("a bulk allocation without free pages %s",
	    failed ? "failed" : "did not fail");

	if (kmem_cache_alloc_bulk(cache_b, GFP_KERNEL, NR_BULK, p)) {
		kmem_cache_free_bulk(cache_b, NR_BULK, p);
		say("a bulk allocation of %d objects after it worked", NR_BULK);
	}
	kvfree(p);
	return 0;
}

/* All of ksize() belongs to the user, and nothing behind it. */
static int whole_size(void)
{
	size_t size, sizes = 0;

	for (size = 1; size <= 8192; size += 1 + size / 16) {
		size_t whole;
		u8 *p = hide(kmalloc(size, GFP_KERNEL));

		if (!p)
			return -ENOMEM;
		whole = ksize(p);
		memset(p, 0xff, whole);
		kfree(p);
		sizes++;
	}
	say("wrote all of ksize() for %zu sizes", sizes);
	return 0;
}

static void *slots[NR_SLOTS], *ctor_slots[NR_SLOTS], *typesafe_slots[NR_SLOTS];
static atomic_long_t operations, moves, remote_frees;

static int some_node(void)
{
	int node = get_random_u32_below(nr_node_ids + 1);

	return node < nr_node_ids && node_online(node) ? node : NUMA_NO_NODE;
}

static void count_remote(const void *p)
{
	if (page_to_nid(virt_to_page(p)) != numa_node_id())
		atomic_long_inc(&remote_frees);
}

static void stress_kmalloc(unsigned int slot)
{
	size_t size = get_random_u32_inclusive(sizeof(struct object), 2048);
	struct object *p = kmalloc_node(size, GFP_KERNEL, some_node());

	if (p)
		memset(hide(p), 0xff, size);
	p = xchg(&slots[slot], p);
	if (!p)
		return;
	count_remote(p);
	if (get_random_u32_below(4))
		kfree(p);
	else
		kfree_rcu(p, rcu);
}

static void stress_cache(struct kmem_cache *s, void **array, unsigned int slot)
{
	void *p = kmem_cache_alloc_node(s, GFP_KERNEL, some_node());

	p = xchg(&array[slot], p);
	if (p) {
		count_remote(p);
		kmem_cache_free(s, p);
	}
}

static void stress_bulk(void)
{
	int i, nr = get_random_u32_inclusive(1, NR_BATCH);
	void *p[NR_BATCH];

	if (!kmem_cache_alloc_bulk(cache_a, GFP_KERNEL, nr, p))
		return;
	cond_resched();
	for (i = 0; i < nr / 2; i++)
		kmem_cache_free(cache_a, p[i]);
	kmem_cache_free_bulk(cache_a, nr - i, p + i);
}

static void stress_nolock(void)
{
	void *p = kmalloc_nolock(get_random_u32_inclusive(1, 512), 0,
				 NUMA_NO_NODE);

	if (p) {
		cond_resched();
		kfree_nolock(p);
	}
}

static int stress_thread(void *unused)
{
	while (!kthread_should_stop()) {
		unsigned int slot = get_random_u32_below(NR_SLOTS);

		switch (get_random_u32_below(6)) {
		case 0:
		case 1:
			stress_kmalloc(slot);
			break;
		case 2:
			stress_cache(cache_ctor, ctor_slots, slot);
			break;
		case 3:
			stress_cache(cache_typesafe, typesafe_slots, slot);
			break;
		case 4:
			stress_bulk();
			break;
		case 5:
			stress_nolock();
			break;
		}
		if (atomic_long_inc_return(&operations) % 64 == 0) {
			unsigned int cpu = get_random_u32_below(nr_cpu_ids);

			if (cpu_online(cpu) &&
			    !set_cpus_allowed_ptr(current, cpumask_of(cpu)))
				atomic_long_inc(&moves);
		}
		cond_resched();
	}
	return 0;
}

static int stress(void)
{
	struct task_struct *threads[16];
	int i, nr = min_t(int, 2 * num_online_cpus(), ARRAY_SIZE(threads));

	for (i = 0; i < nr; i++) {
		threads[i] = kthread_run(stress_thread, NULL, "canary-stress/%d", i);
		if (IS_ERR(threads[i]))
			return PTR_ERR(threads[i]);
	}
	for (i = 0; i < STRESS_SECONDS; i++) {
		schedule_timeout_uninterruptible(HZ);
		rcu_barrier();
		kmem_cache_shrink(cache_a);
	}
	for (i = 0; i < nr; i++)
		kthread_stop(threads[i]);
	for (i = 0; i < NR_SLOTS; i++) {
		kfree(slots[i]);
		if (ctor_slots[i])
			kmem_cache_free(cache_ctor, ctor_slots[i]);
		if (typesafe_slots[i])
			kmem_cache_free(cache_typesafe, typesafe_slots[i]);
		slots[i] = NULL;
		ctor_slots[i] = NULL;
		typesafe_slots[i] = NULL;
	}
	rcu_barrier();
	say("%ld operations of %d threads on %u CPUs and %u nodes, %ld moves to another CPU, %ld frees from another node",
	    atomic_long_read(&operations), nr, num_online_cpus(),
	    num_online_nodes(), atomic_long_read(&moves),
	    atomic_long_read(&remote_frees));
	return 0;
}

static ssize_t run_case(struct file *unused, const char __user *from,
			size_t count, loff_t *pos)
{
	char name[32];
	int err;

	if (count == 0 || count >= sizeof(name))
		return -EINVAL;
	if (copy_from_user(name, from, count))
		return -EFAULT;
	name[count] = '\0';
	strim(name);

	if (!strcmp(name, "words"))
		err = words();
	else if (!strcmp(name, "ksize"))
		err = whole_size();
	else if (!strcmp(name, "rcu"))
		err = rcu();
	else if (!strcmp(name, "bulk-failure"))
		err = bulk_failure();
	else if (!strcmp(name, "stress"))
		err = stress();
	else if (!strcmp(name, "zero-byte"))
		err = overflow(0);
	else if (!strcmp(name, "overflow"))
		err = overflow('A');
	else if (!strcmp(name, "late-overflow"))
		err = late_overflow();
	else if (!strcmp(name, "usercopy"))
		err = usercopy(from, count);
	else if (!strcmp(name, "double-free"))
		err = double_free();
	else if (!strcmp(name, "free-page"))
		err = free_page_as_object();
	else if (!strcmp(name, "wrong-cache"))
		err = free_to_wrong_cache();
	else
		err = -EINVAL;
	return err ?: count;
}

static const struct file_operations case_fops = {
	.owner = THIS_MODULE,
	.write = run_case,
};

static void ctor(void *p)
{
	memset(p, FILL, SIZE);
}

static int __init slab_canary_test_init(void)
{
	cache_a = kmem_cache_create_usercopy("canary_test_a", SIZE, 0, 0, 0,
					     SIZE, NULL);
	cache_b = kmem_cache_create("canary_test_b", SIZE, 0, 0, NULL);
	cache_ctor = kmem_cache_create("canary_test_ctor", SIZE, 0, 0, ctor);
	cache_typesafe = kmem_cache_create("canary_test_rcu", SIZE, 0,
					   SLAB_TYPESAFE_BY_RCU, NULL);
	if (!cache_a || !cache_b || !cache_ctor || !cache_typesafe) {
		kmem_cache_destroy(cache_typesafe);
		kmem_cache_destroy(cache_ctor);
		kmem_cache_destroy(cache_b);
		kmem_cache_destroy(cache_a);
		return -ENOMEM;
	}
	file = debugfs_create_file("slab-canary-test", 0200, NULL, NULL,
				   &case_fops);
	return 0;
}
module_init(slab_canary_test_init);

/* There is no exit: the misuses leak objects and tasks. */
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Uses and misuses slab objects");
