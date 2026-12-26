/* SPDX-License-Identifier: GPL-2.0-only */
/* The system calls of patch 0096. libbpf has no functions for them. */
#ifndef ATTACH_H
#define ATTACH_H

#include <bpf/libbpf.h>
#include <errno.h>
#include <linux/bpf.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>

/*
 * Has the kernel take over the programs of the map, which comes before the
 * first link. libbpf keeps the value that it writes for that to itself. This
 * function writes it, and then fails to create a link without a range.
 */
static inline int fault_prepare(const struct bpf_map *map)
{
	struct bpf_link *link = bpf_map__attach_struct_ops(map);

	if (link) {
		bpf_link__destroy(link);
		return -EINVAL;
	}
	return errno == EOPNOTSUPP ? 0 : -errno;
}

static inline void fault_attr(union bpf_attr *attr, int map_fd, const void *start,
			      size_t len, unsigned int flags)
{
	memset(attr, 0, sizeof(*attr));
	attr->link_create.map_fd = map_fd;
	attr->link_create.attach_type = BPF_FAULT_OPS;
	attr->link_create.fault.start = (unsigned long)start;
	attr->link_create.fault.len = len;
	attr->link_create.fault.flags = flags;
}

/* Returns the file descriptor of the link, or -errno. */
static inline int fault_attach(int map_fd, const void *start, size_t len,
			       unsigned int flags)
{
	union bpf_attr attr;
	int fd;

	fault_attr(&attr, map_fd, start, len, flags);
	fd = syscall(__NR_bpf, BPF_LINK_CREATE, &attr, sizeof(attr));
	return fd < 0 ? -errno : fd;
}

/* Returns 0 or -errno. */
static inline int fault_command(int link_fd, unsigned int flags,
				const void *start, size_t len)
{
	union bpf_attr attr;

	memset(&attr, 0, sizeof(attr));
	attr.link_fault_cmd.link_fd = link_fd;
	attr.link_fault_cmd.flags = flags;
	attr.link_fault_cmd.start = (unsigned long)start;
	attr.link_fault_cmd.len = len;
	return syscall(__NR_bpf, BPF_LINK_FAULT_OPS_CMD, &attr, sizeof(attr)) ?
		       -errno : 0;
}

#endif
