/* SPDX-License-Identifier: GPL-2.0 */
/* The ioctls of modules/mock_gpu.c, for the module and for gpu-load.c. */
#ifndef MOCK_GPU_H
#define MOCK_GPU_H

#include <drm/drm.h>

/* What a job does. The last two finish before the jobs that already run. */
enum mock_gpu_kind {
	MOCK_GPU_RUNS, /* it keeps the mock GPU busy for duration_us */
	MOCK_GPU_FAILS, /* the driver cannot start it */
	MOCK_GPU_SKIPS, /* the driver has nothing to do for it */
};

/* Queues one job. */
struct mock_gpu_submit {
	__u32 duration_us;
	__u32 kind; /* enum mock_gpu_kind */
	__u32 job; /* out: the number of the job in this client, from 0 */
	__u32 pad;
};

/* Waits for the job, and tells how long it was in the queue and on the GPU. */
struct mock_gpu_wait {
	__u32 job;
	__u32 pad;
	__u64 queued_ns; /* out */
	__u64 ran_ns; /* out */
};

#define DRM_MOCK_GPU_SUBMIT 0x00
#define DRM_MOCK_GPU_WAIT 0x01
#define DRM_MOCK_GPU_STOP 0x02

#define DRM_IOCTL_MOCK_GPU_SUBMIT \
	DRM_IOWR(DRM_COMMAND_BASE + DRM_MOCK_GPU_SUBMIT, struct mock_gpu_submit)
#define DRM_IOCTL_MOCK_GPU_WAIT \
	DRM_IOWR(DRM_COMMAND_BASE + DRM_MOCK_GPU_WAIT, struct mock_gpu_wait)
/* The module removes the GPU when no client is left after this. */
#define DRM_IOCTL_MOCK_GPU_STOP DRM_IO(DRM_COMMAND_BASE + DRM_MOCK_GPU_STOP)

#endif
