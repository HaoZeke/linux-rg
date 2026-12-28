/* Multi-thread IPv4 loopback ping-pong. Each thread pair is one TCP
 * connection to 127.0.0.1. The server echoes a fixed payload and the
 * client checks it. This goes through the IP path, so the kernel reads
 * dst_entry.tclassid and updates dst_entry.__rcuref.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define PAYLOAD 32
#define BASE_PORT 20000

struct pair {
	int id;
	int seconds;
	int server_error;
	int client_error;
	unsigned long ops;
};

static int write_full(int fd, const void *buf, size_t len)
{
	const unsigned char *p = buf;

	while (len) {
		ssize_t n = write(fd, p, len);

		if (n < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		if (n == 0)
			return -1;
		p += (size_t)n;
		len -= (size_t)n;
	}
	return 0;
}

static int read_full(int fd, void *buf, size_t len)
{
	unsigned char *p = buf;

	while (len) {
		ssize_t n = read(fd, p, len);

		if (n < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		if (n == 0)
			return -1;
		p += (size_t)n;
		len -= (size_t)n;
	}
	return 0;
}

static void *server_main(void *arg)
{
	struct pair *w = arg;
	struct sockaddr_in addr;
	struct pollfd pfd;
	int lfd, fd, one = 1;
	unsigned char buf[PAYLOAD];

	lfd = socket(AF_INET, SOCK_STREAM, 0);
	if (lfd < 0) {
		w->server_error = 1;
		return NULL;
	}
	if (setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one)) < 0) {
		w->server_error = 1;
		close(lfd);
		return NULL;
	}
	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_port = htons((unsigned short)(BASE_PORT + w->id));
	addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	if (bind(lfd, (struct sockaddr *)&addr, sizeof(addr)) < 0 ||
	    listen(lfd, 1) < 0) {
		w->server_error = 1;
		close(lfd);
		return NULL;
	}
	pfd.fd = lfd;
	pfd.events = POLLIN;
	if (poll(&pfd, 1, 10000) <= 0) {
		w->server_error = 1;
		close(lfd);
		return NULL;
	}
	fd = accept(lfd, NULL, NULL);
	if (fd < 0) {
		w->server_error = 1;
		close(lfd);
		return NULL;
	}
	if (setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one)) < 0)
		w->server_error = 1;
	while (w->server_error == 0) {
		if (read_full(fd, buf, sizeof(buf)) < 0)
			break;
		if (write_full(fd, buf, sizeof(buf)) < 0) {
			w->server_error = 1;
			break;
		}
	}
	close(fd);
	close(lfd);
	return NULL;
}

static int connect_retry(int fd, const struct sockaddr_in *addr)
{
	int spins = 0;

	for (;;) {
		if (connect(fd, (const struct sockaddr *)addr, sizeof(*addr)) == 0)
			return 0;
		if (errno != ECONNREFUSED && errno != EINTR)
			return -1;
		if (++spins > 2000)
			return -1;
		usleep(1000);
	}
}

static void *client_main(void *arg)
{
	struct pair *w = arg;
	struct sockaddr_in addr;
	struct timespec start, now, deadline;
	unsigned char buf[PAYLOAD], got[PAYLOAD];
	int fd, one = 1;
	unsigned long ops = 0;

	memset(buf, 0x5a, sizeof(buf));
	fd = socket(AF_INET, SOCK_STREAM, 0);
	if (fd < 0) {
		w->client_error = 1;
		return NULL;
	}
	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_port = htons((unsigned short)(BASE_PORT + w->id));
	addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	if (connect_retry(fd, &addr) < 0) {
		w->client_error = 1;
		close(fd);
		return NULL;
	}
	if (setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one)) < 0) {
		w->client_error = 1;
		close(fd);
		return NULL;
	}
	if (clock_gettime(CLOCK_MONOTONIC, &start) < 0) {
		w->client_error = 1;
		close(fd);
		return NULL;
	}
	deadline = start;
	deadline.tv_sec += w->seconds;
	for (;;) {
		if (clock_gettime(CLOCK_MONOTONIC, &now) < 0) {
			w->client_error = 1;
			break;
		}
		if (now.tv_sec > deadline.tv_sec ||
		    (now.tv_sec == deadline.tv_sec &&
		     now.tv_nsec >= deadline.tv_nsec))
			break;
		if (write_full(fd, buf, sizeof(buf)) < 0 ||
		    read_full(fd, got, sizeof(got)) < 0 ||
		    memcmp(buf, got, sizeof(buf)) != 0) {
			w->client_error = 1;
			break;
		}
		ops++;
	}
	w->ops = ops;
	close(fd);
	return NULL;
}

int main(int argc, char **argv)
{
	int threads, seconds, i, errors = 0;
	unsigned long ops = 0, elapsed_ms, ops_per_s;
	struct pair *pairs;
	pthread_t *servers, *clients;
	struct timespec t0, t1;
	double elapsed;

	if (argc != 3) {
		fprintf(stderr, "usage: loopback-load THREADS SECONDS\n");
		return 2;
	}
	threads = atoi(argv[1]);
	seconds = atoi(argv[2]);
	if (threads < 1 || threads > 64 || seconds < 1 || seconds > 120)
		return 2;
	pairs = calloc((size_t)threads, sizeof(*pairs));
	servers = calloc((size_t)threads, sizeof(*servers));
	clients = calloc((size_t)threads, sizeof(*clients));
	if (!pairs || !servers || !clients)
		return 1;
	for (i = 0; i < threads; i++) {
		pairs[i].id = i;
		pairs[i].seconds = seconds;
		if (pthread_create(&servers[i], NULL, server_main, &pairs[i]) != 0)
			return 1;
	}
	if (clock_gettime(CLOCK_MONOTONIC, &t0) < 0)
		return 1;
	for (i = 0; i < threads; i++) {
		if (pthread_create(&clients[i], NULL, client_main, &pairs[i]) != 0)
			return 1;
	}
	for (i = 0; i < threads; i++)
		pthread_join(clients[i], NULL);
	if (clock_gettime(CLOCK_MONOTONIC, &t1) < 0)
		return 1;
	for (i = 0; i < threads; i++) {
		pthread_join(servers[i], NULL);
		ops += pairs[i].ops;
		errors += pairs[i].server_error + pairs[i].client_error;
	}
	elapsed = (double)(t1.tv_sec - t0.tv_sec) +
		  (double)(t1.tv_nsec - t0.tv_nsec) / 1000000000.0;
	if (elapsed < 0.001)
		elapsed = 0.001;
	elapsed_ms = (unsigned long)(elapsed * 1000.0);
	ops_per_s = (unsigned long)((double)ops / elapsed);
	printf("RESULT threads=%d seconds=%d ops=%lu bytes=%lu ops_per_s=%lu elapsed_ms=%lu errors=%d\n",
	       threads, seconds, ops, ops * PAYLOAD, ops_per_s, elapsed_ms, errors);
	free(pairs);
	free(servers);
	free(clients);
	if (errors || ops == 0)
		return 1;
	return 0;
}
