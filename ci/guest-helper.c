// SPDX-License-Identifier: 0BSD
/*
 * What the guest of the boot test needs and busybox does not have.
 *
 *   guest-helper waitfor FILE MS
 *	Print FILE, sleep until the kernel notifies a change of it, print it
 *	again. Exit 1 when MS milliseconds pass without a change.
 *   guest-helper memhog MIB
 *	Write a number into every page of MIB MiB of memory, then read them.
 *	Exit 1 when a page holds another number.
 *   guest-helper listen PORT
 *	Copy one TCP connection to the standard output.
 *   guest-helper send ADDRESS PORT
 *	Copy the standard input to a TCP connection. The listener has five
 *	seconds to appear.
 *   guest-helper udp-listen PORT
 *	Copy one UDP datagram to the standard output.
 *   guest-helper udp-send ADDRESS PORT
 *	Send the standard input as one UDP datagram.
 *   guest-helper drop COMMAND [ARG]...
 *	Run COMMAND as a uid that cannot read a mode of 000.
 */
#include <arpa/inet.h>
#include <fcntl.h>
#include <grp.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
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

static int memhog(size_t mib)
{
	size_t i, step = 4096 / sizeof(i), count = (mib << 20) / sizeof(i);
	volatile size_t *p;

	p = mmap(NULL, mib << 20, PROT_READ | PROT_WRITE,
		 MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
	if (p == MAP_FAILED)
		return 1;
	for (i = 0; i < count; i += step)
		p[i] = i;
	for (i = 0; i < count; i += step)
		if (p[i] != i)
			return 1;
	return 0;
}

static int copy(int in, int out)
{
	static char buf[65536];
	ssize_t n, done, put;

	while ((n = read(in, buf, sizeof(buf))) > 0) {
		for (done = 0; done < n; done += put) {
			put = write(out, buf + done, n - done);
			if (put <= 0)
				return 1;
		}
	}
	return n < 0;
}

static int receive(int port)
{
	struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(port) };
	int one = 1, s = socket(AF_INET, SOCK_STREAM, 0);

	setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	if (bind(s, (struct sockaddr *)&a, sizeof(a)) || listen(s, 1))
		return 1;
	return copy(accept(s, NULL, NULL), STDOUT_FILENO);
}

static int transmit(const char *address, int port)
{
	struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(port) };
	int s, tries;

	if (inet_pton(AF_INET, address, &a.sin_addr) != 1)
		return 1;
	for (tries = 0; tries < 50; tries++) {
		s = socket(AF_INET, SOCK_STREAM, 0);
		if (!connect(s, (struct sockaddr *)&a, sizeof(a)))
			return copy(STDIN_FILENO, s);
		close(s);
		usleep(100000);
	}
	return 1;
}

static int udp_receive(int port)
{
	struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(port) };
	char buf[2048];
	ssize_t n;
	int s = socket(AF_INET, SOCK_DGRAM, 0);

	if (s < 0 || bind(s, (struct sockaddr *)&a, sizeof(a)))
		return 1;
	n = recv(s, buf, sizeof(buf), 0);
	if (n < 0 || write(STDOUT_FILENO, buf, n) != n)
		return 1;
	return 0;
}

static int udp_transmit(const char *address, int port)
{
	struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(port) };
	char buf[2048];
	ssize_t n;
	int s;

	if (inet_pton(AF_INET, address, &a.sin_addr) != 1)
		return 1;
	n = read(STDIN_FILENO, buf, sizeof(buf));
	if (n <= 0)
		return 1;
	s = socket(AF_INET, SOCK_DGRAM, 0);
	if (s < 0 || sendto(s, buf, n, 0, (struct sockaddr *)&a, sizeof(a)) != n)
		return 1;
	return 0;
}

static int drop(char **argv)
{
	gid_t unused = 0;

	if (setgroups(0, &unused) != 0)
		return 1;
	if (setregid(65534, 65534) != 0)
		return 1;
	if (setreuid(65534, 65534) != 0)
		return 1;
	execvp(argv[0], argv);
	return 1;
}

int main(int argc, char **argv)
{
	if (argc == 4 && !strcmp(argv[1], "waitfor"))
		return waitfor(argv[2], atoi(argv[3]));
	if (argc == 3 && !strcmp(argv[1], "memhog"))
		return memhog(atoi(argv[2]));
	if (argc == 3 && !strcmp(argv[1], "listen"))
		return receive(atoi(argv[2]));
	if (argc == 4 && !strcmp(argv[1], "send"))
		return transmit(argv[2], atoi(argv[3]));
	if (argc == 3 && !strcmp(argv[1], "udp-listen"))
		return udp_receive(atoi(argv[2]));
	if (argc == 4 && !strcmp(argv[1], "udp-send"))
		return udp_transmit(argv[2], atoi(argv[3]));
	if (argc >= 3 && !strcmp(argv[1], "drop"))
		return drop(argv + 2);
	return 2;
}
