// SPDX-License-Identifier: GPL-2.0-only
/*
 * Keeps Bluetooth sockets from executables that were not named when the
 * fence was loaded. Covers every AF_BLUETOOTH protocol, including HCI,
 * L2CAP, SCO, and RFCOMM, so neither an unprivileged program nor a
 * non-allowlisted privileged helper can silently scan BLE beacons.
 *
 * The allowlist is keyed by the superblock device and inode of exe_file,
 * not by process name: prctl and a symlink to another binary do not pass.
 * Callers in a nested user namespace are always refused.
 */
#include "vmlinux.h"
#include <bpf/bpf_helpers.h>
#include <bpf/bpf_tracing.h>
#include <bpf/bpf_core_read.h>
#include "fence.h"
#include "record.bpf.h"

char LICENSE[] SEC("license") = "GPL";

/* Inodes allowed to create AF_BLUETOOTH sockets. The loader fills this. */
struct {
	__uint(type, BPF_MAP_TYPE_HASH);
	__uint(max_entries, FENCE_BT_BINS);
	__type(key, struct bt_bin);
	__type(value, __u32);
} bt_bins SEC(".maps");

static __always_inline bool bt_allowed(void)
{
	struct task_struct *task = bpf_get_current_task_btf();
	const struct cred *cred = BPF_CORE_READ(task, cred);
	struct mm_struct *mm;
	struct file *exe;
	struct inode *inode;
	struct super_block *sb;
	struct bt_bin key = {};

	if (!cred || BPF_CORE_READ(cred, user_ns, level))
		return false;
	mm = BPF_CORE_READ(task, mm);
	if (!mm)
		return false;
	exe = BPF_CORE_READ(mm, exe_file);
	if (!exe)
		return false;
	inode = BPF_CORE_READ(exe, f_inode);
	if (!inode)
		return false;
	sb = BPF_CORE_READ(inode, i_sb);
	if (!sb)
		return false;
	key.dev = fence_encode_dev((__u32)BPF_CORE_READ(sb, s_dev));
	key.ino = BPF_CORE_READ(inode, i_ino);
	if (!key.ino)
		return false;
	return bpf_map_lookup_elem(&bt_bins, &key);
}

SEC("lsm/socket_create")
int BPF_PROG(on_bt_create, int family, int type, int protocol, int kern)
{
	if (kern || family != FENCE_AF_BLUETOOTH)
		return 0;
	if (bt_allowed())
		return 0;
	return refuse(WAY_BT_SOCKET, bpf_get_current_uid_gid(), true) ? -EPERM : 0;
}
