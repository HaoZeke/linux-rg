#include "warp.h"

#include "../include/warp_uapi.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static int write_line(const char *path, const char *line)
{
	char buf[192];
	int fd, n;
	size_t off;
	ssize_t w;

	n = snprintf(buf, sizeof(buf), "%s\n", line);
	if (n < 0 || (size_t)n >= sizeof(buf))
		return -E2BIG;
	fd = open(path, O_WRONLY | O_CLOEXEC);
	if (fd < 0)
		return -errno;
	off = 0;
	while (off < (size_t)n) {
		w = write(fd, buf + off, (size_t)n - off);
		if (w < 0) {
			int err = errno;

			if (err == EINTR)
				continue;
			close(fd);
			return -err;
		}
		off += (size_t)w;
	}
	close(fd);
	return 0;
}

int underlay_setup(const char *phys, const char *endpoint_ip, unsigned port,
		  unsigned kern_port, int sock_fd)
{
	char line[160];
	int rc;

	rc = snprintf(line, sizeof(line), "enable %s", phys);
	if (rc < 0 || (size_t)rc >= sizeof(line))
		return -E2BIG;
	rc = write_line(WARP_SECFS_UNDERLAY, line);
	if (rc < 0)
		return rc;

	rc = snprintf(line, sizeof(line), "add_udp %s %u", endpoint_ip, port);
	if (rc < 0 || (size_t)rc >= sizeof(line))
		return -E2BIG;
	rc = write_line(WARP_SECFS_UNDERLAY, line);
	if (rc < 0)
		return rc;

	if (kern_port != 0) {
		rc = snprintf(line, sizeof(line), "reg_kern_udp %u", kern_port);
		if (rc < 0 || (size_t)rc >= sizeof(line))
			return -E2BIG;
		rc = write_line(WARP_SECFS_UNDERLAY, line);
		if (rc < 0)
			return rc;
	}

	rc = snprintf(line, sizeof(line), "reg_sock %d", sock_fd);
	if (rc < 0 || (size_t)rc >= sizeof(line))
		return -E2BIG;
	return write_line(WARP_SECFS_UNDERLAY, line);
}

int hold_underlay_socket(const char *phys, const char *ip, unsigned port)
{
	int fd, on;
	struct sockaddr_in local, remote;

	fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	if (fd < 0)
		return -errno;
	on = 1;
	setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
	if (setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, phys, strlen(phys) + 1) < 0) {
		int err = errno;

		close(fd);
		return -err;
	}
	memset(&local, 0, sizeof(local));
	local.sin_family = AF_INET;
	if (bind(fd, (struct sockaddr *)&local, sizeof(local)) < 0) {
		int err = errno;

		close(fd);
		return -err;
	}
	memset(&remote, 0, sizeof(remote));
	remote.sin_family = AF_INET;
	remote.sin_port = htons((uint16_t)port);
	if (inet_pton(AF_INET, ip, &remote.sin_addr) != 1) {
		close(fd);
		return -EINVAL;
	}
	if (connect(fd, (struct sockaddr *)&remote, sizeof(remote)) < 0) {
		int err = errno;

		close(fd);
		return -err;
	}
	return fd;
}

int seal_command(const char *command)
{
	return write_line(WARP_SECFS_SEAL, command);
}

int seal_read(char *buf, size_t cap)
{
	return read_text_file(WARP_SECFS_SEAL, buf, cap);
}
