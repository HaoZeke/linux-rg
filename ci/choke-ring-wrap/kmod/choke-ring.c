// SPDX-License-Identifier: GPL-2.0
/*
 * Read the CHOKe ring and stop or wake veth0.
 *
 * The ring lives in sch_choke.c. This module copies that struct so it can
 * read head, tail, and the holes. It is built with the same compiler and
 * the same kernel headers as sch_choke.o. A layout mismatch fails the
 * live==qlen check in the guest instead of reporting a wrapped ring.
 *
 * veth0 is one transmit queue, so CHOKe is TCQ_F_ONETXQUEUE. While that
 * queue is stopped, dequeue returns before sch_choke's dequeue, and the
 * packets stay in the ring.
 */
#include <linux/errno.h>
#include <linux/if.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/netdevice.h>
#include <linux/proc_fs.h>
#include <linux/rtnetlink.h>
#include <linux/skbuff.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/uaccess.h>
#include <net/pkt_sched.h>
#include <net/red.h>
#include <net/sch_generic.h>

#define CHOKE_MAX_QUEUE (128 * 1024 - 1)

struct choke_sched_data {
	u32 limit;
	unsigned char flags;
	struct red_parms parms;
	struct red_vars vars;
	struct {
		u32 prob_drop;
		u32 prob_mark;
		u32 forced_drop;
		u32 forced_mark;
		u32 pdrop;
		u32 matched;
	} stats;
	unsigned int head;
	unsigned int tail;
	unsigned int tab_mask;
	struct sk_buff **tab;
};

static struct proc_dir_entry *choke_proc;

static struct net_device *choke_dev(void)
{
	return __dev_get_by_name(&init_net, "veth0");
}

static struct Qdisc *choke_qdisc(struct net_device *dev)
{
	struct netdev_queue *txq;
	struct Qdisc *sch;

	if (!dev || dev->num_tx_queues < 1)
		return NULL;
	txq = netdev_get_tx_queue(dev, 0);
	sch = rtnl_dereference(txq->qdisc);
	if (!sch || !sch->ops || strcmp(sch->ops->id, "choke") != 0)
		return NULL;
	return sch;
}

static int choke_snapshot(char *text, size_t len)
{
	struct net_device *dev;
	struct Qdisc *sch;
	struct choke_sched_data *q;
	unsigned int head, tail, mask, limit, span, live, qlen, matched;
	unsigned int prob, forced, pdrop;
	unsigned int idx, guard, txq, stopped, flags;

	rtnl_lock();
	dev = choke_dev();
	sch = choke_qdisc(dev);
	if (!sch) {
		rtnl_unlock();
		return scnprintf(text, len, "error not-choke\n");
	}
	q = qdisc_priv(sch);
	spin_lock_bh(qdisc_lock(sch));
	head = q->head;
	tail = q->tail;
	mask = q->tab_mask;
	limit = q->limit;
	qlen = qdisc_qlen(sch);
	matched = READ_ONCE(q->stats.matched);
	prob = READ_ONCE(q->stats.prob_drop);
	forced = READ_ONCE(q->stats.forced_drop);
	pdrop = READ_ONCE(q->stats.pdrop);
	live = 0;
	if (!q->tab || mask == 0 || mask > 1024 || (mask & (mask + 1)) != 0 ||
	    head > mask || tail > mask || limit == 0 || limit > CHOKE_MAX_QUEUE) {
		spin_unlock_bh(qdisc_lock(sch));
		rtnl_unlock();
		return scnprintf(text, len, "error layout\n");
	}
	/* head == tail is the empty check, including after the ring has
	 * wrapped, so a wrapped ring still holds its skbs outside that
	 * range. Count the whole table then.
	 */
	if (head == tail) {
		span = 0;
		if (qlen > 0) {
			for (idx = 0; idx <= mask; idx++)
				if (q->tab[idx])
					live++;
		}
	} else {
		span = (tail - head) & mask;
		idx = head;
		guard = 0;
		while (idx != tail) {
			if (q->tab[idx])
				live++;
			idx = (idx + 1) & mask;
			if (++guard > mask) {
				spin_unlock_bh(qdisc_lock(sch));
				rtnl_unlock();
				return scnprintf(text, len, "error layout\n");
			}
		}
	}
	spin_unlock_bh(qdisc_lock(sch));
	txq = dev->num_tx_queues;
	stopped = netif_xmit_stopped(netdev_get_tx_queue(dev, 0));
	flags = sch->flags;
	rtnl_unlock();
	return scnprintf(text, len,
			 "head=%u tail=%u qlen=%u span=%u mask=%u limit=%u matched=%u live=%u txq=%u stopped=%u flags=%u prob=%u forced=%u pdrop=%u\n",
			 head, tail, qlen, span, mask, limit, matched, live,
			 txq, stopped, flags, prob, forced, pdrop);
}

static ssize_t choke_read(struct file *file, char __user *ubuf, size_t len,
			  loff_t *off)
{
	char text[256];
	int n;

	if (*off)
		return 0;
	n = choke_snapshot(text, sizeof(text));
	if (n < 0)
		return n;
	if (len < (size_t)n)
		return -EINVAL;
	if (copy_to_user(ubuf, text, n))
		return -EFAULT;
	*off = n;
	return n;
}

static ssize_t choke_write(struct file *file, const char __user *ubuf,
			   size_t len, loff_t *off)
{
	char cmd[16];
	struct net_device *dev;
	size_t n;

	if (len == 0 || len >= sizeof(cmd))
		return -EINVAL;
	if (copy_from_user(cmd, ubuf, len))
		return -EFAULT;
	cmd[len] = 0;
	n = len;
	while (n > 0 && (cmd[n - 1] == '\n' || cmd[n - 1] == '\r'))
		cmd[--n] = 0;
	rtnl_lock();
	dev = choke_dev();
	if (!dev) {
		rtnl_unlock();
		return -ENODEV;
	}
	if (strcmp(cmd, "stop") == 0)
		netif_stop_queue(dev);
	else if (strcmp(cmd, "wake") == 0)
		netif_wake_queue(dev);
	else {
		rtnl_unlock();
		return -EINVAL;
	}
	rtnl_unlock();
	return len;
}

static const struct proc_ops choke_proc_ops = {
	.proc_read = choke_read,
	.proc_write = choke_write,
};

static int __init choke_ring_init(void)
{
	choke_proc = proc_create("choke-ring", 0600, NULL, &choke_proc_ops);
	if (!choke_proc)
		return -ENOMEM;
	return 0;
}

static void __exit choke_ring_exit(void)
{
	proc_remove(choke_proc);
}

module_init(choke_ring_init);
module_exit(choke_ring_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Read the CHOKe ring and stop or wake veth0");
