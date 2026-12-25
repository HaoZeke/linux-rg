/* SPDX-License-Identifier: GPL-2.0-only */
/* The verdict that both sets of programs share, with its bookkeeping. */
#ifndef LINUX_RG_RECORD_BPF_H
#define LINUX_RG_RECORD_BPF_H

#define EPERM 1

/*
 * Read-only data is frozen before the programs load, so nobody can turn a
 * fence into an audit later. Another mode needs another load.
 */
const volatile bool audit;

struct {
	__uint(type, BPF_MAP_TYPE_ARRAY);
	__uint(max_entries, WAY_COUNT);
	__type(key, __u32);
	__type(value, __u64);
} hits SEC(".maps");

struct {
	__uint(type, BPF_MAP_TYPE_LRU_HASH);
	__uint(max_entries, FENCE_SEEN);
	__type(key, struct fence_who);
	__type(value, __u64);
} seen SEC(".maps");

/* Notes what a fence met. Returns whether to refuse it. */
static __always_inline bool refuse(__u32 way, __u32 uid, bool task)
{
	struct fence_who who = { .way = way, .uid = uid };
	__u64 one = 1, *count;

	count = bpf_map_lookup_elem(&hits, &way);
	if (count)
		__sync_fetch_and_add(count, 1);
	if (task)
		bpf_get_current_comm(who.comm, sizeof(who.comm));
	count = bpf_map_lookup_elem(&seen, &who);
	if (count)
		__sync_fetch_and_add(count, 1);
	else
		bpf_map_update_elem(&seen, &who, &one, BPF_NOEXIST);
	return !audit;
}

#endif
