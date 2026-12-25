#include "warp.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static void usage(void)
{
	fprintf(stderr,
		"usage: warp-portal --origin TEXT --go-fd N --status-fd N\n");
	exit(2);
}

static int parse_fd(const char *text)
{
	unsigned long value;

	if (parse_bounded(text, 65535, &value))
		return -1;
	return (int)value;
}

int main(int argc, char **argv)
{
	const char *origin = NULL;
	int go_fd = -1, status_fd = -1;
	int i;

	warp_prog = "warp-portal";
	for (i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--origin") && i + 1 < argc)
			origin = argv[++i];
		else if (!strcmp(argv[i], "--go-fd") && i + 1 < argc)
			go_fd = parse_fd(argv[++i]);
		else if (!strcmp(argv[i], "--status-fd") && i + 1 < argc)
			status_fd = parse_fd(argv[++i]);
		else
			usage();
	}
	if (!origin_ok(origin) || go_fd < 0 || status_fd < 0)
		usage();
	return portal_daemon(origin, go_fd, status_fd);
}
