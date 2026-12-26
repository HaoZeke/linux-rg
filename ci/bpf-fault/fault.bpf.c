// SPDX-License-Identifier: GPL-2.0-only
// The programs of patch 0096 that fault-test and fault-bench attach, and some
// that the verifier has to refuse.
#include "vmlinux.h"
#include <bpf/bpf_helpers.h>
#include <bpf/bpf_tracing.h>
#include "fault.h"

#define EAGAIN 11

char LICENSE[] SEC("license") = "GPL";

// The content of the memory: page N of the range is value N.
struct {
	__uint(type, BPF_MAP_TYPE_ARRAY);
	__uint(max_entries, IMAGE_PAGES);
	__uint(map_flags, BPF_F_MMAPABLE);
	__type(key, __u32);
	__type(value, struct image_page);
} image SEC(".maps");

// The pre-images. The user program can make it smaller before it loads this.
struct {
	__uint(type, BPF_MAP_TYPE_RINGBUF);
	__uint(max_entries, 8 << 20);
} records SEC(".maps");

unsigned long base;		// address of page 0
unsigned long refuse;		// the program returns an error for this page
unsigned long last_address;	// what the last fault was about
unsigned long relocate;		// add this to the first word, do not fill
int again;			// so many times return -EAGAIN

unsigned long missing_runs;
unsigned long wp_runs;
unsigned long full;		// the ring buffer had no space

static __always_inline int decide(const struct bpf_fault_ops_ctx *fault)
{
	last_address = fault->real_address;
	if (refuse && fault->address == refuse)
		return -1;
	if (again > 0) {
		__sync_fetch_and_add(&again, -1);
		return -EAGAIN;
	}
	return 0;
}

SEC("struct_ops/handle_page_fault")
int BPF_PROG(fill, struct bpf_fault_ops_ctx *fault, unsigned char *page)
{
	__u32 index = (fault->address - base) / PAGE_BYTES;
	struct image_page *source;
	int err;

	__sync_fetch_and_add(&missing_runs, 1);
	err = decide(fault);
	if (err)
		return err;
	if (relocate) {
		*(unsigned long *)page += relocate;
		return 0;
	}
	source = bpf_map_lookup_elem(&image, &index);
	if (!source)
		return -1;
	return bpf_probe_read_kernel(page, PAGE_BYTES, source);
}

SEC("struct_ops/handle_wp_fault")
int BPF_PROG(save, struct bpf_fault_ops_ctx *fault, const unsigned char *page)
{
	struct record *record;
	int err;

	__sync_fetch_and_add(&wp_runs, 1);
	err = decide(fault);
	if (err)
		return err;
	record = bpf_ringbuf_reserve(&records, sizeof(*record), 0);
	if (!record) {
		__sync_fetch_and_add(&full, 1);
		return -EAGAIN;
	}
	record->address = fault->address;
	bpf_probe_read_kernel(record->page, PAGE_BYTES, page);
	bpf_ringbuf_submit(record, BPF_RB_NO_WAKEUP);
	return 0;
}

SEC(".struct_ops.link")
struct fault_ops ops = {
	.handle_page_fault = (void *)fill,
	.handle_wp_fault = (void *)save,
};

SEC("?.struct_ops.link")
struct fault_ops only_missing = {
	.handle_page_fault = (void *)fill,
};

// What follows is loaded one at a time. "sum" has to pass, as it stays inside
// of the page.
SEC("?struct_ops/handle_wp_fault")
int BPF_PROG(sum, struct bpf_fault_ops_ctx *fault, const unsigned char *page)
{
	last_address = page[0] + page[PAGE_BYTES - 1] +
		       page[fault->real_address % PAGE_BYTES];
	return 0;
}

SEC("?.struct_ops.link")
struct fault_ops good_bounds = { .handle_wp_fault = (void *)sum };

SEC("?struct_ops/handle_page_fault")
int BPF_PROG(past_end, struct bpf_fault_ops_ctx *fault, unsigned char *page)
{
	page[PAGE_BYTES] = 1;
	return 0;
}

SEC("?.struct_ops.link")
struct fault_ops bad_past_end = { .handle_page_fault = (void *)past_end };

SEC("?struct_ops/handle_page_fault")
int BPF_PROG(any_index, struct bpf_fault_ops_ctx *fault, unsigned char *page)
{
	page[fault->real_address % (2 * PAGE_BYTES)] = 1;
	return 0;
}

SEC("?.struct_ops.link")
struct fault_ops bad_any_index = { .handle_page_fault = (void *)any_index };

SEC("?struct_ops/handle_page_fault")
int BPF_PROG(helper_past_end, struct bpf_fault_ops_ctx *fault, unsigned char *page)
{
	return bpf_probe_read_kernel(page, PAGE_BYTES + 8, (void *)fault);
}

SEC("?.struct_ops.link")
struct fault_ops bad_helper_past_end = { .handle_page_fault = (void *)helper_past_end };

SEC("?struct_ops/handle_wp_fault")
int BPF_PROG(wp_write, struct bpf_fault_ops_ctx *fault, const unsigned char *page)
{
	*(unsigned char *)page = 1;
	return 0;
}

SEC("?.struct_ops.link")
struct fault_ops bad_wp_write = { .handle_wp_fault = (void *)wp_write };

SEC("?struct_ops/handle_wp_fault")
int BPF_PROG(wp_helper_write, struct bpf_fault_ops_ctx *fault, const unsigned char *page)
{
	return bpf_probe_read_kernel((void *)page, 8, (void *)fault);
}

SEC("?.struct_ops.link")
struct fault_ops bad_wp_helper_write = { .handle_wp_fault = (void *)wp_helper_write };

SEC("?struct_ops/handle_page_fault")
int BPF_PROG(ctx_write, struct bpf_fault_ops_ctx *fault, unsigned char *page)
{
	fault->address = page[0];
	return 0;
}

SEC("?.struct_ops.link")
struct fault_ops bad_ctx_write = { .handle_page_fault = (void *)ctx_write };

SEC("?struct_ops.s/handle_page_fault")
int BPF_PROG(sleeper, struct bpf_fault_ops_ctx *fault, unsigned char *page)
{
	return bpf_copy_from_user(page, 8, (void *)fault->address);
}

SEC("?.struct_ops.link")
struct fault_ops bad_sleeper = { .handle_page_fault = (void *)sleeper };

// A program that writes to its page must not get into this array.
struct {
	__uint(type, BPF_MAP_TYPE_PROG_ARRAY);
	__uint(max_entries, 1);
	__type(key, __u32);
	__type(value, __u32);
} jumps SEC(".maps");

SEC("?struct_ops/handle_wp_fault")
int BPF_PROG(jump, struct bpf_fault_ops_ctx *fault, const unsigned char *page)
{
	bpf_tail_call(ctx, &jumps, 0);
	return 0;
}

SEC("?.struct_ops.link")
struct fault_ops jumper = {
	.handle_page_fault = (void *)fill,
	.handle_wp_fault = (void *)jump,
};

// Another type of struct_ops, which has no business in a page fault.
SEC("?struct_ops/test_1")
int BPF_PROG(dummy_test, struct bpf_dummy_ops_state *state)
{
	return 0;
}

SEC("?.struct_ops.link")
struct bpf_dummy_ops other_type = { .test_1 = (void *)dummy_test };
