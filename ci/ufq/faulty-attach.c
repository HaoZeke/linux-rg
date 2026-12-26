// SPDX-License-Identifier: GPL-2.0-only
/*
 * Minimal loader for ci/ufq/faulty.bpf.c: attaches a test UFQ struct_ops
 * object for the requested duration (or until SIGTERM/SIGINT), then detaches.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <bpf/bpf.h>
#include <bpf/libbpf.h>

static volatile sig_atomic_t stop;

static void on_sig(int sig)
{
	(void)sig;
	stop = 1;
}

int main(int argc, char **argv)
{
	struct bpf_object *obj = NULL;
	struct bpf_map *map;
	struct bpf_link *link = NULL;
	unsigned int secs;
	int err;

	if (argc != 3) {
		fprintf(stderr, "usage: %s OBJ.bpf.o SECONDS\n", argv[0]);
		return 2;
	}
	secs = (unsigned int)strtoul(argv[2], NULL, 10);

	signal(SIGINT, on_sig);
	signal(SIGTERM, on_sig);

	obj = bpf_object__open_file(argv[1], NULL);
	if (!obj) {
		fprintf(stderr, "open %s failed\n", argv[1]);
		return 1;
	}
	err = bpf_object__load(obj);
	if (err) {
		fprintf(stderr, "load %s failed: %s\n", argv[1], strerror(-err));
		bpf_object__close(obj);
		return 1;
	}
	map = bpf_object__find_map_by_name(obj, "faulty_ops");
	if (!map) {
		fprintf(stderr, "faulty_ops map missing in %s\n", argv[1]);
		bpf_object__close(obj);
		return 1;
	}
	link = bpf_map__attach_struct_ops(map);
	if (!link) {
		fprintf(stderr, "attach %s failed: %s\n", argv[1], strerror(errno));
		bpf_object__close(obj);
		return 1;
	}
	printf("attached faulty=%s\n", argv[1]);
	fflush(stdout);

	while (secs > 0 && !stop)
		secs = sleep(secs);

	bpf_link__destroy(link);
	bpf_object__close(obj);
	return 0;
}
