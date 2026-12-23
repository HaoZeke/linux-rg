// SPDX-License-Identifier: 0BSD
/*
 * What the guest of the boot test needs and busybox does not have.
 *
 *   guest-helper waitfor FILE MS
 *	Print FILE, sleep until the kernel notifies a change of it, print it
 *	again. Exit 1 when MS milliseconds pass without a change.
 */
#include <fcntl.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int waitfor(const char *path, int ms)
{
	struct pollfd p = { .events = POLLPRI };
	char buf[4096];
	ssize_t n;
	int i;

	p.fd = open(path, O_RDONLY);
	if (p.fd < 0)
		return 1;
	for (i = 0; i < 2; i++) {
		if (i && poll(&p, 1, ms) != 1)
			return 1;
		n = pread(p.fd, buf, sizeof(buf), 0);
		if (n <= 0 || write(STDOUT_FILENO, buf, n) != n)
			return 1;
	}
	return 0;
}

int main(int argc, char **argv)
{
	if (argc == 4 && !strcmp(argv[1], "waitfor"))
		return waitfor(argv[2], atoi(argv[3]));
	return 2;
}
