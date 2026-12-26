// SPDX-License-Identifier: GPL-2.0-only
/*
 * Records the file pages one process inserts. filemap_add_folio() is the
 * insertion the page cache uses for a fault and for readahead. It may be
 * inlined, so the hook is the noinline body __filemap_add_folio().
 *
 * The loader tries the fentry program and, if that program will not load,
 * the kprobe. Only the pid the loader writes into target_tgid is kept, so
 * the recorder's own faults are not part of the working set.
 */
#include "vmlinux.h"
#include <bpf/bpf_core_read.h>
#include <bpf/bpf_helpers.h>
#include <bpf/bpf_tracing.h>
#include "snapbpf.h"

char LICENSE[] SEC("license") = "GPL";

struct {
	__uint(type, BPF_MAP_TYPE_ARRAY);
	__uint(max_entries, 1);
	__type(key, __u32);
	__type(value, __u32);
} target_tgid SEC(".maps");

struct {
	__uint(type, BPF_MAP_TYPE_HASH);
	__uint(max_entries, 65536);
	__type(key, struct snap_key);
	__type(value, struct snap_val);
} working_set SEC(".maps");

/* PG_head is bit 6. A small folio is one page, and its _nr_pages field
 * lives in the following page, so that field is read only for a large folio.
 */
static __always_inline __u32 folio_bytes(struct folio *folio)
{
	__u64 flags;
	__u32 nr;

	if (!folio)
		return 4096;
	flags = BPF_CORE_READ(folio, flags.f);
	if ((flags & (1ULL << 6)) == 0)
		return 4096;
	nr = BPF_CORE_READ(folio, _nr_pages);
	if (nr < 1 || nr > 4096)
		return 4096;
	return nr << 12;
}

static __always_inline void note(struct address_space *mapping,
				 struct folio *folio, __u64 index)
{
	__u32 zero = 0;
	__u32 *want;
	__u32 dev;
	__u64 tgid;
	struct inode *inode;
	struct super_block *sb;
	struct snap_key key = {};
	struct snap_val *old;
	struct snap_val val = {};

	want = bpf_map_lookup_elem(&target_tgid, &zero);
	tgid = bpf_get_current_pid_tgid() >> 32;
	if (!want || *want == 0 || *want != (__u32)tgid)
		return;
	inode = BPF_CORE_READ(mapping, host);
	if (!inode)
		return;
	sb = BPF_CORE_READ(inode, i_sb);
	if (!sb)
		return;
	dev = BPF_CORE_READ(sb, s_dev);
	key.dev = dev;
	key.ino = BPF_CORE_READ(inode, i_ino);
	key.offset = index << 12;
	if (!key.ino)
		return;
	old = bpf_map_lookup_elem(&working_set, &key);
	if (old) {
		old->hits += 1;
		return;
	}
	val.len = folio_bytes(folio);
	val.hits = 1;
	bpf_map_update_elem(&working_set, &key, &val, BPF_NOEXIST);
}

SEC("fentry/__filemap_add_folio")
int BPF_PROG(trace_filemap_add_folio, struct address_space *mapping,
	     struct folio *folio, unsigned long index, unsigned int gfp,
	     void **shadowp)
{
	note(mapping, folio, index);
	return 0;
}

SEC("kprobe/__filemap_add_folio")
int trace_filemap_add_folio_kprobe(struct pt_regs *ctx)
{
	struct address_space *mapping = (struct address_space *)PT_REGS_PARM1(ctx);
	struct folio *folio = (struct folio *)PT_REGS_PARM2(ctx);
	unsigned long index = (unsigned long)PT_REGS_PARM3(ctx);

	note(mapping, folio, index);
	return 0;
}
