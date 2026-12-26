// SPDX-License-Identifier: GPL-2.0
/* Minimal libbpf loader for scx_throttle_probe.bpf.c. */

#include <signal.h>
#include <stdio.h>
#include <unistd.h>

#include <bpf/libbpf.h>
#include <scx/common.h>
#include "scx_throttle_probe.skel.h"

static volatile sig_atomic_t g_stop;

static void handle_sig(int sig)
{
	(void)sig;
	g_stop = 1;
}

static int libbpf_print_cb(enum libbpf_print_level level, const char *fmt,
			   va_list args)
{
	if (level == LIBBPF_DEBUG)
		return 0;
	return vfprintf(stderr, fmt, args);
}

int main(void)
{
	struct scx_throttle_probe_bpf *skel;
	struct bpf_link *link;

	libbpf_set_print(libbpf_print_cb);
	signal(SIGINT, handle_sig);
	signal(SIGTERM, handle_sig);

	skel = SCX_OPS_OPEN(throttle_probe_ops, scx_throttle_probe_bpf);
	SCX_OPS_LOAD(skel, throttle_probe_ops, scx_throttle_probe_bpf, uei);
	link = SCX_OPS_ATTACH(skel, throttle_probe_ops, scx_throttle_probe_bpf);

	fprintf(stdout, "scx_throttle_probe: attached\n");
	fflush(stdout);

	while (!g_stop && !UEI_EXITED(skel, uei))
		usleep(50000);

	bpf_link__destroy(link);
	UEI_REPORT(skel, uei);
	scx_throttle_probe_bpf__destroy(skel);
	fprintf(stdout, "scx_throttle_probe: detached\n");
	fflush(stdout);
	return 0;
}
