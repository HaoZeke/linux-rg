/* SPDX-License-Identifier: GPL-2.0 */
#include <errno.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <bpf/bpf.h>
#include <bpf/libbpf.h>
#include <scx/common.h>

#include "rg_seat.h"
#include "rg_seat.bpf.skel.h"

struct rg_seat_handle {
	struct rg_seat_bpf *skel;
	struct bpf_link *link;
	int nr_possible_cpus;
};

static bool g_verbose;
static volatile sig_atomic_t g_exit_req;

static void rg_sig_handler(int sig)
{
	(void)sig;
	g_exit_req = 1;
}

int rg_seat_install_signals(void)
{
	struct sigaction sa;

	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = rg_sig_handler;
	g_exit_req = 0;
	if (sigaction(SIGINT, &sa, NULL) != 0)
		return -errno;
	if (sigaction(SIGTERM, &sa, NULL) != 0)
		return -errno;
	return 0;
}

int rg_seat_exit_requested(void)
{
	return g_exit_req ? 1 : 0;
}

static int rg_libbpf_print(enum libbpf_print_level level, const char *fmt,
			   va_list args)
{
	if (level == LIBBPF_DEBUG && !g_verbose)
		return 0;
	return vfprintf(stderr, fmt, args);
}

static void fill_exit_status(struct rg_seat_bpf *skel,
			     struct rg_seat_exit_status *out)
{
	if (!out)
		return;
	memset(out, 0, sizeof(*out));
	if (!skel)
		return;
	out->exited = UEI_EXITED(skel, uei) ? 1 : 0;
	if (out->exited) {
		out->kind = skel->data->uei.kind;
		out->exit_code = skel->data->uei.exit_code;
		snprintf(out->reason, sizeof(out->reason), "%.*s",
			 (int)(sizeof(out->reason) - 1),
			 skel->data->uei.reason);
		snprintf(out->msg, sizeof(out->msg), "%.*s",
			 (int)(sizeof(out->msg) - 1),
			 skel->data->uei.msg);
	}
}

struct rg_seat_handle *rg_seat_attach(const struct rg_seat_config *cfg,
				      char *err_buf, size_t err_buf_len)
{
	struct rg_seat_handle *h;
	int err;
	uint32_t i;

	if (!cfg) {
		snprintf(err_buf, err_buf_len, "null config");
		return NULL;
	}

	g_verbose = cfg->verbose != 0;
	libbpf_set_print(rg_libbpf_print);

	h = calloc(1, sizeof(*h));
	if (!h) {
		snprintf(err_buf, err_buf_len, "out of memory");
		return NULL;
	}

	h->nr_possible_cpus = libbpf_num_possible_cpus();
	if (h->nr_possible_cpus <= 0) {
		snprintf(err_buf, err_buf_len,
			 "libbpf_num_possible_cpus failed (%d)",
			 h->nr_possible_cpus);
		free(h);
		return NULL;
	}

	h->skel = rg_seat_bpf__open();
	if (!h->skel) {
		snprintf(err_buf, err_buf_len,
			 "rg_seat_bpf__open failed: %s", strerror(errno));
		free(h);
		return NULL;
	}

	h->skel->struct_ops.rg_seat_ops->hotplug_seq = scx_hotplug_seq();
	SCX_ENUM_INIT(h->skel);
	UEI_SET_SIZE(h->skel, rg_seat_ops, uei);

	h->skel->rodata->nr_cpus = cfg->nr_cpus ? cfg->nr_cpus : 1;
	h->skel->rodata->nr_llcs = cfg->nr_llcs ? cfg->nr_llcs : 1;
	h->skel->rodata->slice_ns = cfg->slice_ns
		? cfg->slice_ns
		: (RG_SEAT_DEFAULT_SLICE_US * 1000ULL);
	for (i = 0; i < RG_SEAT_MAX_CPUS; i++) {
		h->skel->rodata->cpu_to_llc[i] = cfg->cpu_to_llc[i];
		h->skel->rodata->cpu_capacity[i] = cfg->cpu_capacity[i];
	}

	err = rg_seat_bpf__load(h->skel);
	if (err) {
		snprintf(err_buf, err_buf_len,
			 "rg_seat_bpf__load failed (%d): %s",
			 err, strerror(-err));
		rg_seat_bpf__destroy(h->skel);
		free(h);
		return NULL;
	}

	__SCX_OPS_DISABLE_AUTOATTACH(h->skel, rg_seat_ops);
	h->link = bpf_map__attach_struct_ops(h->skel->maps.rg_seat_ops);
	if (!h->link) {
		err = -errno;
		snprintf(err_buf, err_buf_len,
			 "attach_struct_ops failed (%d): %s",
			 err, strerror(-err));
		rg_seat_bpf__destroy(h->skel);
		free(h);
		return NULL;
	}

	return h;
}

int rg_seat_poll_exited(struct rg_seat_handle *h,
			struct rg_seat_exit_status *out)
{
	if (!h || !h->skel)
		return -EINVAL;
	fill_exit_status(h->skel, out);
	return UEI_EXITED(h->skel, uei) ? 1 : 0;
}

int rg_seat_read_stats(struct rg_seat_handle *h, struct rg_seat_stats *out)
{
	int fd, cpu;
	uint32_t idx;
	uint64_t *percpu;

	if (!h || !h->skel || !out)
		return -EINVAL;

	memset(out, 0, sizeof(*out));
	fd = bpf_map__fd(h->skel->maps.stats);
	if (fd < 0)
		return -EBADF;

	percpu = calloc((size_t)h->nr_possible_cpus, sizeof(uint64_t));
	if (!percpu)
		return -ENOMEM;

	for (idx = 0; idx < RG_STAT_NR_STATS; idx++) {
		if (bpf_map_lookup_elem(fd, &idx, percpu) == 0) {
			uint64_t sum = 0;

			for (cpu = 0; cpu < h->nr_possible_cpus; cpu++)
				sum += percpu[cpu];
			out->counters[idx] = sum;
		}
	}

	free(percpu);
	return 0;
}

void rg_seat_detach(struct rg_seat_handle *h,
		    struct rg_seat_exit_status *out)
{
	if (!h)
		return;
	if (h->link) {
		bpf_link__destroy(h->link);
		h->link = NULL;
	}
	fill_exit_status(h->skel, out);
	if (h->skel) {
		rg_seat_bpf__destroy(h->skel);
		h->skel = NULL;
	}
	free(h);
}
