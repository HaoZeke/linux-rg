// SPDX-License-Identifier: GPL-2.0-only
/*
 * Denies an open of the sysfs files that leak a local sensor, for every
 * caller except root in the initial user namespace and an exempt uid.
 *
 * chmod on these files does stick: kernfs stores the new mode. It does not
 * last. IIO sets mode 0444 again each time it creates the attribute, and a
 * thermal or cpufreq attribute is born 0444 the same way. This program
 * refuses the open while the mode is still 0444.
 *
 * The names are the dentries after symlink resolution. /sys/bus/iio/devices
 * and /sys/class/thermal are symlinks, and cpuN/cpufreq is a symlink to
 * cpufreq/policyN. Matching the path string before that walk would miss them.
 */
#include "vmlinux.h"
#include <bpf/bpf_core_read.h>
#include <bpf/bpf_helpers.h>
#include <bpf/bpf_tracing.h>
#include "ways.h"

char LICENSE[] SEC("license") = "GPL";

#define NAME 32
#define SYSFS_MAGIC 0x62656572UL
#define EACCES 13

const volatile __u32 exempt_uids[SANDBOX_EXEMPT];
const volatile __u32 exempt_count;
const volatile bool audit;

struct {
	__uint(type, BPF_MAP_TYPE_ARRAY);
	__uint(max_entries, SANDBOX_WAY_COUNT);
	__type(key, __u32);
	__type(value, __u64);
} hits SEC(".maps");

static __always_inline bool privileged(void)
{
	const struct cred *cred = BPF_CORE_READ(bpf_get_current_task_btf(), cred);
	__u32 uid, i;

	if (!cred)
		return false;
	uid = BPF_CORE_READ(cred, euid.val);
	if (!BPF_CORE_READ(cred, user_ns, level) && !uid)
		return true;
	for (i = 0; i < SANDBOX_EXEMPT && i < exempt_count; i++)
		if (exempt_uids[i] == uid)
			return true;
	return false;
}

static __always_inline bool copy_name(struct dentry *dentry, char *out)
{
	const unsigned char *name;

	name = BPF_CORE_READ(dentry, d_name.name);
	if (!name)
		return false;
	return bpf_probe_read_kernel_str(out, NAME, name) > 1;
}

/* lit is a string literal. The size is its length without the NUL. */
#define PREFIX(buf, lit) (!bpf_strncmp((buf), sizeof(lit) - 1, (lit)))
#define EXACT(buf, lit) (PREFIX((buf), lit) && (buf)[sizeof(lit) - 1] == '\0')

static __always_inline int classify(struct file *file)
{
	char leaf[NAME], parent[NAME], grand[NAME];
	struct dentry *dentry, *up, *up2;

	dentry = BPF_CORE_READ(file, f_path.dentry);
	if (!dentry || BPF_CORE_READ(dentry, d_sb, s_magic) != SYSFS_MAGIC)
		return -1;
	if (!copy_name(dentry, leaf))
		return -1;
	up = BPF_CORE_READ(dentry, d_parent);
	if (!up || !copy_name(up, parent))
		return -1;
	up2 = BPF_CORE_READ(up, d_parent);
	if (!up2 || !copy_name(up2, grand))
		return -1;

	if ((PREFIX(leaf, "in_accel_") || PREFIX(leaf, "in_anglvel_") ||
	     PREFIX(leaf, "in_magn_") || PREFIX(leaf, "in_pressure_")) &&
	    PREFIX(parent, "iio:device"))
		return SANDBOX_WAY_IIO;
	if (EXACT(leaf, "temp") && PREFIX(parent, "thermal_zone"))
		return SANDBOX_WAY_THERMAL;
	if (EXACT(leaf, "scaling_cur_freq") &&
	    ((EXACT(parent, "cpufreq") && PREFIX(grand, "cpu")) ||
	     (PREFIX(parent, "policy") && EXACT(grand, "cpufreq"))))
		return SANDBOX_WAY_FREQ;
	return -1;
}

static __always_inline bool note(__u32 way)
{
	__u64 *count = bpf_map_lookup_elem(&hits, &way);

	if (count)
		__sync_fetch_and_add(count, 1);
	return !audit;
}

SEC("lsm/file_open")
int BPF_PROG(on_open, struct file *file)
{
	int way;

	if (!file || privileged())
		return 0;
	way = classify(file);
	if (way < 0)
		return 0;
	if (note(way))
		return -EACCES;
	return 0;
}
