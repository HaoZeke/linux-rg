/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Write one PSI trigger to /proc/pressure/cpu, then the same bytes
 * plus a newline on a second open. psi.kernel= on the command line is
 * old or new. The bare string is 21 bytes and has no newline.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static const char bare[] = "some 5000000 10000000";

_Static_assert(sizeof(bare) - 1 == 21, "bare trigger is 21 bytes");

static int write_trigger(const char *buf, size_t len, int *err)
{
	int fd;
	ssize_t n;

	fd = open("/proc/pressure/cpu", O_WRONLY | O_CLOEXEC);
	if (fd < 0) {
		*err = errno;
		return -1;
	}
	n = write(fd, buf, len);
	if (n < 0)
		*err = errno;
	else
		*err = 0;
	if (close(fd) != 0 && n >= 0) {
		*err = errno;
		return -1;
	}
	return (int)n;
}

static const char *kernel_kind(void)
{
	FILE *cmd;
	char line[4096];
	const char *kind = "missing";

	cmd = fopen("/proc/cmdline", "r");
	if (!cmd)
		return kind;
	if (fgets(line, sizeof(line), cmd)) {
		if (strstr(line, "psi.kernel=old"))
			kind = "old";
		else if (strstr(line, "psi.kernel=new"))
			kind = "new";
	}
	fclose(cmd);
	return kind;
}

int main(void)
{
	char nl[sizeof(bare)];
	int bare_n, bare_err, nl_n, nl_err;
	size_t bare_len = sizeof(bare) - 1;
	size_t nl_len = bare_len + 1;

	memcpy(nl, bare, bare_len);
	nl[bare_len] = '\n';
	bare_n = write_trigger(bare, bare_len, &bare_err);
	nl_n = write_trigger(nl, nl_len, &nl_err);
	printf("psi-trigger: result kernel=%s bare_len=%zu bare=%d bare_errno=%d nl_len=%zu nl=%d nl_errno=%d\n",
	       kernel_kind(), bare_len, bare_n, bare_err, nl_len, nl_n, nl_err);
	return 0;
}
