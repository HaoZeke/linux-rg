// SPDX-License-Identifier: GPL-2.0
/*
 * Submit two discard bios, with a gap between them, as one plugged batch.
 *
 * BLKDISCARD holds the block-device inode lock until the discard completes,
 * so two ioctls on the same device cannot be in flight together and cannot
 * merge. A filesystem issues the bios directly. This file does the same for
 * the discard-gap harness: write "major:minor off len off len" (bytes) to
 * /proc/discard-gap while the queue is quiesced, then read that file after
 * the queue runs again. The read reports the errno of each bio.
 */
#include <linux/bio.h>
#include <linux/blk_types.h>
#include <linux/blkdev.h>
#include <linux/completion.h>
#include <linux/err.h>
#include <linux/errno.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/mutex.h>
#include <linux/proc_fs.h>
#include <linux/uaccess.h>

struct gap_slot {
	struct completion done;
	blk_status_t status;
	struct bio *bio;
};

static DEFINE_MUTEX(gap_lock);
static struct file *gap_bdev;
static struct gap_slot gap_slot[2];
static int gap_queued;

static void gap_endio(struct bio *bio)
{
	struct gap_slot *slot = bio->bi_private;

	slot->status = bio->bi_status;
	complete(&slot->done);
}

static void gap_drop_unsubmitted(void)
{
	int i;

	for (i = 0; i < 2; i++) {
		if (gap_slot[i].bio) {
			bio_put(gap_slot[i].bio);
			gap_slot[i].bio = NULL;
		}
	}
	if (gap_bdev) {
		fput(gap_bdev);
		gap_bdev = NULL;
	}
}

static struct bio *gap_alloc(struct block_device *bdev, sector_t sector,
			     sector_t nr_sects, struct gap_slot *slot)
{
	struct bio *bio;

	bio = bio_alloc(bdev, 0, REQ_OP_DISCARD | REQ_SYNC, GFP_KERNEL);
	if (!bio)
		return NULL;
	bio->bi_iter.bi_sector = sector;
	bio->bi_iter.bi_size = nr_sects << SECTOR_SHIFT;
	bio->bi_end_io = gap_endio;
	bio->bi_private = slot;
	slot->bio = bio;
	slot->status = BLK_STS_OK;
	init_completion(&slot->done);
	return bio;
}

static ssize_t gap_write(struct file *file, const char __user *ubuf,
			 size_t len, loff_t *ppos)
{
	char buf[128];
	unsigned int maj, min;
	unsigned long long off[2], nbytes[2];
	struct block_device *bdev;
	struct blk_plug plug;
	sector_t sector[2], nr_sects[2];
	int i;

	if (len == 0 || len >= sizeof(buf))
		return -EINVAL;
	if (copy_from_user(buf, ubuf, len))
		return -EFAULT;
	buf[len] = '\0';
	if (sscanf(buf, "%u:%u %llu %llu %llu %llu", &maj, &min,
		   &off[0], &nbytes[0], &off[1], &nbytes[1]) != 6)
		return -EINVAL;

	for (i = 0; i < 2; i++) {
		if (!nbytes[i] || ((off[i] | nbytes[i]) & (SECTOR_SIZE - 1)))
			return -EINVAL;
		sector[i] = off[i] >> SECTOR_SHIFT;
		nr_sects[i] = nbytes[i] >> SECTOR_SHIFT;
	}

	mutex_lock(&gap_lock);
	if (gap_queued) {
		mutex_unlock(&gap_lock);
		return -EBUSY;
	}
	gap_bdev = bdev_file_open_by_dev(MKDEV(maj, min),
					 BLK_OPEN_READ | BLK_OPEN_WRITE,
					 NULL, NULL);
	if (IS_ERR(gap_bdev)) {
		int err = PTR_ERR(gap_bdev);

		gap_bdev = NULL;
		mutex_unlock(&gap_lock);
		return err;
	}
	bdev = file_bdev(gap_bdev);
	if (!bdev_max_discard_sectors(bdev) ||
	    nr_sects[0] > bdev_max_discard_sectors(bdev) ||
	    nr_sects[1] > bdev_max_discard_sectors(bdev)) {
		gap_drop_unsubmitted();
		mutex_unlock(&gap_lock);
		return -EOPNOTSUPP;
	}
	if (!blk_queue_quiesced(bdev_get_queue(bdev))) {
		gap_drop_unsubmitted();
		mutex_unlock(&gap_lock);
		return -EBUSY;
	}
	if (!gap_alloc(bdev, sector[0], nr_sects[0], &gap_slot[0]) ||
	    !gap_alloc(bdev, sector[1], nr_sects[1], &gap_slot[1])) {
		gap_drop_unsubmitted();
		mutex_unlock(&gap_lock);
		return -ENOMEM;
	}

	gap_queued = 1;
	mutex_unlock(&gap_lock);

	blk_start_plug(&plug);
	submit_bio(gap_slot[0].bio);
	submit_bio(gap_slot[1].bio);
	blk_finish_plug(&plug);
	return len;
}

static ssize_t gap_read(struct file *file, char __user *ubuf, size_t len,
			loff_t *ppos)
{
	char out[64];
	int err[2];
	int i, n;

	if (*ppos)
		return 0;

	mutex_lock(&gap_lock);
	if (!gap_queued) {
		mutex_unlock(&gap_lock);
		return -EINVAL;
	}
	mutex_unlock(&gap_lock);

	for (i = 0; i < 2; i++) {
		if (!wait_for_completion_timeout(&gap_slot[i].done, 30 * HZ))
			return -ETIMEDOUT;
	}

	mutex_lock(&gap_lock);
	if (!gap_queued) {
		mutex_unlock(&gap_lock);
		return -EINVAL;
	}
	for (i = 0; i < 2; i++) {
		err[i] = -blk_status_to_errno(gap_slot[i].status);
		if (gap_slot[i].bio) {
			bio_put(gap_slot[i].bio);
			gap_slot[i].bio = NULL;
		}
	}
	if (gap_bdev) {
		fput(gap_bdev);
		gap_bdev = NULL;
	}
	gap_queued = 0;
	mutex_unlock(&gap_lock);

	n = scnprintf(out, sizeof(out), "errno_a=%d errno_b=%d\n", err[0], err[1]);
	if (n > len)
		n = len;
	if (copy_to_user(ubuf, out, n))
		return -EFAULT;
	*ppos = n;
	return n;
}

static const struct proc_ops gap_proc_ops = {
	.proc_read	= gap_read,
	.proc_write	= gap_write,
	.proc_lseek	= default_llseek,
};

static int __init gap_submit_init(void)
{
	if (!proc_create("discard-gap", 0600, NULL, &gap_proc_ops))
		return -ENOMEM;
	return 0;
}
device_initcall(gap_submit_init);
