// SPDX-License-Identifier: GPL-2.0
/*
 * A render node for the mock GPU that the KUnit tests of the DRM scheduler use.
 * Processes open /dev/dri/renderD128 and queue jobs of a given duration. The
 * mock GPU runs one job at a time, and drm_sched picks the next one. With
 * credits=2 drm_sched gives it a second job while the first one runs.
 *
 * The driver does what amdgpu does for the DRM cgroup controller. A kernel
 * without the controller has the same node, and drm_sched does what it does
 * there. insmod returns when DRM_IOCTL_MOCK_GPU_STOP has removed the GPU.
 */

#include <linux/completion.h>
#include <linux/xarray.h>

#include <drm/drm_drv.h>
#include <drm/drm_file.h>
#include <drm/drm_ioctl.h>
#include <drm/drm_kunit_helpers.h>

#include "mock_scheduler.c"
#include "mock-gpu.h"

static unsigned int credits = 1;
module_param(credits, uint, 0444);
MODULE_PARM_DESC(credits, "How many jobs the mock GPU has at a time");

/* Beside the DRM_MOCK_SCHED_JOB_ flags of struct drm_mock_sched_job. */
#define JOB_FAILS BIT(16)
#define JOB_SKIPS BIT(17)

struct mock_gpu {
	struct drm_device drm;
	struct kunit *test;
	struct drm_mock_scheduler *sched;
	struct completion stop;
	wait_queue_head_t closed;
	atomic_t clients;
};

struct mock_gpu_client {
	struct mutex lock; /* one job at a time gets its number and its fences */
	struct drm_mock_sched_entity *entity;
	struct xarray jobs; /* a struct mock_gpu_job for each */
	u32 next;
};

struct mock_gpu_job {
	struct drm_sched_fence *fence;
	ktime_t submitted;
};

static struct mock_gpu *to_mock_gpu(struct drm_device *drm)
{
	return container_of(drm, struct mock_gpu, drm);
}

static struct dma_fence *mock_gpu_run_job(struct drm_sched_job *job)
{
	unsigned long flags = drm_sched_job_to_mock_job(job)->flags;

	if (flags & JOB_FAILS)
		return ERR_PTR(-ECANCELED);
	if (flags & JOB_SKIPS)
		return NULL;
	return mock_sched_run_job(job);
}

/* A job that never ran has no fence of the hardware. */
static bool mock_gpu_job_ran(struct drm_sched_job *job)
{
	return !(drm_sched_job_to_mock_job(job)->flags & (JOB_FAILS | JOB_SKIPS));
}

static void mock_gpu_free_job(struct drm_sched_job *job)
{
	if (mock_gpu_job_ran(job))
		mock_sched_free_job(job);
	else
		drm_sched_job_cleanup(job);
}

static void mock_gpu_cancel_job(struct drm_sched_job *job)
{
	if (mock_gpu_job_ran(job))
		mock_sched_cancel_job(job);
}

static const struct drm_sched_backend_ops mock_gpu_sched_ops = {
	.run_job = mock_gpu_run_job,
	.timedout_job = mock_sched_timedout_job,
	.free_job = mock_gpu_free_job,
	.cancel_job = mock_gpu_cancel_job,
};

static int mock_gpu_open(struct drm_device *drm, struct drm_file *file)
{
	struct mock_gpu_client *client = kzalloc(sizeof(*client), GFP_KERNEL);

	if (!client)
		return -ENOMEM;

	mutex_init(&client->lock);
	xa_init(&client->jobs);
	file->driver_priv = client;
	atomic_inc(&to_mock_gpu(drm)->clients);

	return 0;
}

static void mock_gpu_job_free(struct mock_gpu_job *job)
{
	dma_fence_put(&job->fence->finished);
	kfree(job);
}

static void mock_gpu_postclose(struct drm_device *drm, struct drm_file *file)
{
	struct mock_gpu_client *client = file->driver_priv;
	struct mock_gpu *gpu = to_mock_gpu(drm);
	struct mock_gpu_job *job;
	unsigned long i;

	if (client->entity) {
#ifdef CONFIG_CGROUP_DRM
		drm_sched_cgroup_untrack_sched_entity(file,
						      &client->entity->base);
#endif
		drm_mock_sched_entity_free(client->entity);
	}

	xa_for_each(&client->jobs, i, job)
		mock_gpu_job_free(job);
	xa_destroy(&client->jobs);
	kfree(client);

	if (atomic_dec_and_test(&gpu->clients))
		wake_up(&gpu->closed);
}

/*
 * The first job creates the entity, as in amdgpu. By then the controller has
 * told the client its weight, unless the client is in a hurry.
 */
static void mock_gpu_init_entity(struct mock_gpu *gpu, struct drm_file *file)
{
	struct mock_gpu_client *client = file->driver_priv;

	client->entity = drm_mock_sched_entity_new(gpu->test,
						   DRM_SCHED_PRIORITY_NORMAL,
						   gpu->sched);
#ifdef CONFIG_CGROUP_DRM
	drm_sched_cgroup_track_sched_entity(file, &client->entity->base);
#endif
}

static int mock_gpu_submit(struct drm_device *drm, void *data,
			   struct drm_file *file)
{
	struct mock_gpu_client *client = file->driver_priv;
	struct mock_gpu *gpu = to_mock_gpu(drm);
	struct mock_gpu_submit *args = data;
	struct drm_mock_sched_job *mock;
	struct mock_gpu_job *job;
	int ret;

	if (!args->duration_us || args->duration_us > USEC_PER_SEC ||
	    args->kind > MOCK_GPU_SKIPS)
		return -EINVAL;

	guard(mutex)(&client->lock);

	if (!client->entity)
		mock_gpu_init_entity(gpu, file);

	job = kzalloc(sizeof(*job), GFP_KERNEL);
	if (!job)
		return -ENOMEM;

	ret = xa_insert(&client->jobs, client->next, job, GFP_KERNEL);
	if (ret) {
		kfree(job);
		return ret;
	}

	mock = drm_mock_sched_job_new(gpu->test, client->entity);
	drm_mock_sched_job_set_duration_us(mock, args->duration_us);
	if (args->kind == MOCK_GPU_FAILS)
		mock->flags |= JOB_FAILS;
	else if (args->kind == MOCK_GPU_SKIPS)
		mock->flags |= JOB_SKIPS;
	drm_sched_job_arm(&mock->base);

	job->fence = mock->base.s_fence;
	dma_fence_get(&job->fence->finished);
	job->submitted = ktime_get();
	args->job = client->next++;
	drm_sched_entity_push_job(&mock->base);

	return 0;
}

static int mock_gpu_wait(struct drm_device *drm, void *data,
			 struct drm_file *file)
{
	struct mock_gpu_client *client = file->driver_priv;
	struct mock_gpu_wait *args = data;
	struct mock_gpu_job *job;
	ktime_t start, end;
	long left;

	mutex_lock(&client->lock);
	job = xa_erase(&client->jobs, args->job);
	mutex_unlock(&client->lock);
	if (!job)
		return -ENOENT;

	left = dma_fence_wait_timeout(&job->fence->finished, true, 60 * HZ);
	if (left > 0) {
		start = dma_fence_timestamp(&job->fence->scheduled);
		end = dma_fence_timestamp(&job->fence->finished);
		args->queued_ns = ktime_to_ns(ktime_sub(start, job->submitted));
		/* A kernel can say that a job which never ran ends before its start. */
		args->ran_ns = max(ktime_to_ns(ktime_sub(end, start)), 0);
	}
	mock_gpu_job_free(job);

	return left > 0 ? 0 : left ?: -ETIMEDOUT;
}

static int mock_gpu_stop(struct drm_device *drm, void *data,
			 struct drm_file *file)
{
	complete(&to_mock_gpu(drm)->stop);
	return 0;
}

static const struct drm_ioctl_desc mock_gpu_ioctls[] = {
	DRM_IOCTL_DEF_DRV(MOCK_GPU_SUBMIT, mock_gpu_submit, DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(MOCK_GPU_WAIT, mock_gpu_wait, DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(MOCK_GPU_STOP, mock_gpu_stop, DRM_RENDER_ALLOW),
};

static const struct file_operations mock_gpu_fops = {
	.owner = THIS_MODULE,
	.open = drm_open,
	.release = drm_release,
	.unlocked_ioctl = drm_ioctl,
	.fop_flags = FOP_UNSIGNED_OFFSET,
};

#ifdef CONFIG_CGROUP_DRM
static const struct drm_cgroup_ops mock_gpu_cgroup_ops = {
	.notify_weight = drm_sched_cgroup_notify_weight,
};
#endif

static const struct drm_driver mock_gpu_driver = {
	.driver_features = DRIVER_RENDER,
	.open = mock_gpu_open,
	.postclose = mock_gpu_postclose,
	.ioctls = mock_gpu_ioctls,
	.num_ioctls = ARRAY_SIZE(mock_gpu_ioctls),
	.fops = &mock_gpu_fops,
#ifdef CONFIG_CGROUP_DRM
	.cg_ops = &mock_gpu_cgroup_ops,
#endif
	.name = "mock_gpu",
	.desc = "mock GPU of the DRM scheduler tests",
	.major = 1,
};

static void mock_gpu_serves_processes(struct kunit *test)
{
	struct mock_gpu *gpu;
	struct device *dev;

	dev = drm_kunit_helper_alloc_device(test);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);

	gpu = drm_kunit_helper_alloc_drm_device_with_driver(test, dev,
							    struct mock_gpu, drm,
							    &mock_gpu_driver);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, gpu);

	gpu->test = test;
	init_completion(&gpu->stop);
	init_waitqueue_head(&gpu->closed);
	gpu->sched = drm_mock_sched_new(test, MAX_SCHEDULE_TIMEOUT);
	/* The mock GPU has room for all jobs, and a real one for a few. */
	gpu->sched->base.credit_limit = credits;
	gpu->sched->base.ops = &mock_gpu_sched_ops;

	KUNIT_ASSERT_EQ(test, drm_dev_register(&gpu->drm, 0), 0);

	wait_for_completion(&gpu->stop);
	drm_dev_unregister(&gpu->drm);
	wait_event(gpu->closed, !atomic_read(&gpu->clients));
	drm_mock_sched_fini(gpu->sched);
}

static struct kunit_case mock_gpu_cases[] = {
	KUNIT_CASE_SLOW(mock_gpu_serves_processes),
	{}
};

static struct kunit_suite mock_gpu_suite = {
	.name = "mock_gpu",
	.test_cases = mock_gpu_cases,
};
kunit_test_suite(mock_gpu_suite);
