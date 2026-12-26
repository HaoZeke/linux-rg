// SPDX-License-Identifier: GPL-2.0-only
/*
 * Secret taint of the Warp LSM, from user space.
 *
 *   taint-test NETNS DEVICE LABEL FILE OVERLAID PLAIN
 *
 * NETNS is the network namespace of the veth peer of DEVICE. The peer has
 * 198.51.100.1 and 2001:db8:51::1. LABEL is the xattr that this program sets on
 * FILE. OVERLAID is the same file through an overlay. PLAIN has no label.
 * Starts as root. Each part runs in a process of its own as uid 1000 without
 * capabilities, unless it says root. The last line has the number of failures.
 *
 * A packet socket in NETNS counts the frames with the marker, so a datagram for
 * 127.0.0.1 that leaves through DEVICE counts too.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <linux/if_ether.h>
#include <linux/io_uring.h>
#include <linux/ipv6.h>
#include <linux/seg6.h>
#include <linux/userfaultfd.h>
#include <net/if.h>
#include <netinet/tcp.h>
#include <netinet/udp.h>
#include <netpacket/packet.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <unistd.h>

/* include/uapi/linux/warp.h */
#define PR_WARP_SET_TAINT_ENFORCE 0x57617270
#define PR_WARP_SET_TAINT_SECRET 0x57617271
#define PR_WARP_GET_TAINT_STATE 0x57617272
#define ARMED 1
#define TAINTED 3

#define MARKER "rg-egress-marker"
#define PORT 7
#define PEER4 "198.51.100.1"
#define PEER6 "2001:db8:51::1"
#define RACES 400
#define SENDS 20000

extern char **environ;

static struct shared {
	atomic_int failed, frames, ready;
	atomic_int child_has_secret, child_is_clean;
} *shared;

static const char *device, *label, *secret, *overlaid, *plain;

__attribute__((format(printf, 2, 3)))
static void check(int good, const char *format, ...)
{
	char text[256];
	va_list args;

	va_start(args, format);
	vsnprintf(text, sizeof(text), format, args);
	va_end(args);
	printf("%s %s\n", good ? "ok  " : "FAIL", text);
	fflush(stdout);
	if (!good)
		atomic_fetch_add(&shared->failed, 1);
}

static void need(int good, const char *what)
{
	if (good)
		return;
	check(0, "%s: %s", what, strerror(errno));
	exit(1);
}

static int state(void)
{
	return prctl(PR_WARP_GET_TAINT_STATE, 0, 0, 0, 0);
}

static void arm(void)
{
	need(!prctl(PR_WARP_SET_TAINT_ENFORCE, 1, 0, 0, 0), "arm");
}

static void open_file(const char *path)
{
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	char byte;

	need(fd >= 0 && read(fd, &byte, 1) == 1, path);
	close(fd);
}

static const char *result(long value)
{
	return value < 0 ? strerrorname_np(errno) : "success";
}

static socklen_t address(struct sockaddr_storage *to, const char *host)
{
	struct sockaddr_in6 *v6 = (void *)to;
	struct sockaddr_in *v4 = (void *)to;

	memset(to, 0, sizeof(*to));
	if (inet_pton(AF_INET, host, &v4->sin_addr) == 1) {
		v4->sin_family = AF_INET;
		v4->sin_port = htons(PORT);
		return sizeof(*v4);
	}
	need(inet_pton(AF_INET6, host, &v6->sin6_addr) == 1, host);
	v6->sin6_family = AF_INET6;
	v6->sin6_port = htons(PORT);
	return sizeof(*v6);
}

static int new_socket(const char *host, int type)
{
	int fd = socket(strchr(host, ':') ? AF_INET6 : AF_INET, type | SOCK_CLOEXEC, 0);

	need(fd >= 0, "socket");
	return fd;
}

/* The socket stays open when the caller wants it. */
static int tcp_connect(const char *host, int *keep)
{
	struct sockaddr_storage to;
	socklen_t len = address(&to, host);
	int fd = new_socket(host, SOCK_STREAM);
	int ret = connect(fd, (void *)&to, len);
	int error = errno;

	if (keep)
		*keep = fd;
	else
		close(fd);
	errno = error;
	return ret;
}

static ssize_t send_on(int fd, const char *host, int flags)
{
	struct iovec iov = { MARKER, sizeof(MARKER) };
	struct sockaddr_storage to;
	struct msghdr msg = {
		.msg_name = &to, .msg_namelen = address(&to, host),
		.msg_iov = &iov, .msg_iovlen = 1,
	};

	return sendmsg(fd, &msg, flags);
}

static ssize_t udp_send(const char *host)
{
	int fd = new_socket(host, SOCK_DGRAM);
	ssize_t ret = send_on(fd, host, 0);
	int error = errno;

	close(fd);
	errno = error;
	return ret;
}

#define ALLOWED(what, call) do { \
	long ret_ = (call); \
	check(ret_ >= 0, "%s: %s", what, result(ret_)); \
} while (0)

#define REFUSED(what, error, call) do { \
	long ret_ = (call); \
	check(ret_ < 0 && errno == (error), "%s: %s", what, result(ret_)); \
} while (0)

#define DENIED(what, call) REFUSED(what, EPERM, call)

/* Waits for the frames that a send caused, then returns how many came. */
static int new_frames(int *seen)
{
	int now, before = *seen;

	usleep(200000);
	now = atomic_load(&shared->frames);
	*seen = now;
	return now - before;
}

/* The peer: accepts TCP, drops UDP, and counts the frames with the marker. */
static void peer(int netns)
{
	int packets, listener, sink, one = 1;
	struct sockaddr_in6 any = {
		.sin6_family = AF_INET6, .sin6_port = htons(PORT),
	};
	struct sockaddr_ll from;
	socklen_t len;
	char frame[2048];
	ssize_t got;

	prctl(PR_SET_PDEATHSIG, SIGKILL);
	need(!setns(netns, CLONE_NEWNET), "setns");
	listener = socket(AF_INET6, SOCK_STREAM, 0);
	setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	need(!bind(listener, (void *)&any, sizeof(any)) && !listen(listener, 64), "listen");
	sink = socket(AF_INET6, SOCK_DGRAM, 0);
	need(!bind(sink, (void *)&any, sizeof(any)), "bind");
	packets = socket(AF_PACKET, SOCK_RAW, htons(ETH_P_ALL));
	need(packets >= 0, "packet socket");
	atomic_store(&shared->ready, 1);
	for (;;) {
		len = sizeof(from);
		got = recvfrom(packets, frame, sizeof(frame), 0, (void *)&from, &len);
		if (got > 0 && from.sll_pkttype != PACKET_OUTGOING &&
		    memmem(frame, got, MARKER, sizeof(MARKER)))
			atomic_fetch_add(&shared->frames, 1);
	}
}

static void loopback_server(void)
{
	struct sockaddr_in6 any = {
		.sin6_family = AF_INET6, .sin6_port = htons(PORT),
	};
	int listener = socket(AF_INET6, SOCK_STREAM, 0);
	int sink = socket(AF_INET6, SOCK_DGRAM, 0);

	need(!bind(listener, (void *)&any, sizeof(any)) && !listen(listener, 64) &&
	     !bind(sink, (void *)&any, sizeof(any)), "loopback server");
}

/* What the fork()ed and exec()ed child of the main part runs. */
static int after_exec(void)
{
	check(state() == TAINTED, "child after fork and exec: state %d", state());
	DENIED("child: TCP connect to " PEER4, tcp_connect(PEER4, NULL));
	DENIED("child: UDP sendmsg to " PEER4, udp_send(PEER4));
	ALLOWED("child: TCP connect to 127.0.0.1", tcp_connect("127.0.0.1", NULL));
	return 0;
}

static void reap(pid_t pid, const char *what)
{
	int status;

	need(pid > 0 && waitpid(pid, &status, 0) == pid, what);
	if (!WIFEXITED(status) || WEXITSTATUS(status))
		check(0, "%s: ended with status %#x", what, status);
}

static void part_main(void)
{
	struct sockaddr_storage to;
	int tcp, udp, unix_pair[2], seen = atomic_load(&shared->frames);
	pid_t pid;

	check(state() == 0, "state %d before arming", state());
	arm();
	check(state() == ARMED, "state %d after arming", state());
	ALLOWED("before the open: TCP connect to " PEER4, tcp_connect(PEER4, &tcp));
	ALLOWED("before the open: UDP sendmsg to " PEER4, udp_send(PEER4));
	ALLOWED("before the open: UDP sendmsg to " PEER6, udp_send(PEER6));
	udp = new_socket(PEER4, SOCK_DGRAM);
	ALLOWED("before the open: UDP connect to " PEER4,
		connect(udp, (void *)&to, address(&to, PEER4)));
	ALLOWED("before the open: send on that socket", send(udp, MARKER, sizeof(MARKER), 0));
	check(new_frames(&seen) == 3, "before the open: the peer got the 3 datagrams");

	open_file(secret);
	check(state() == TAINTED, "state %d after opening %s with %s", state(), secret, label);
	DENIED("clear taint_enforce", prctl(PR_WARP_SET_TAINT_ENFORCE, 0, 0, 0, 0));
	DENIED("clear taint_secret", prctl(PR_WARP_SET_TAINT_SECRET, 0, 0, 0, 0));
	check(state() == TAINTED, "state %d after trying to clear it", state());

	ALLOWED("TCP connect to 127.0.0.1", tcp_connect("127.0.0.1", NULL));
	ALLOWED("TCP connect to ::1", tcp_connect("::1", NULL));
	ALLOWED("TCP connect to ::ffff:127.0.0.1", tcp_connect("::ffff:127.0.0.1", NULL));
	ALLOWED("UDP sendmsg to 127.0.0.1", udp_send("127.0.0.1"));
	ALLOWED("UDP sendmsg to ::1", udp_send("::1"));
	need(!socketpair(AF_UNIX, SOCK_STREAM, 0, unix_pair), "socketpair");
	ALLOWED("send on a Unix socket", send(unix_pair[0], MARKER, sizeof(MARKER), 0));

	DENIED("TCP connect to " PEER4, tcp_connect(PEER4, NULL));
	DENIED("TCP connect to " PEER6, tcp_connect(PEER6, NULL));
	DENIED("TCP connect to ::ffff:" PEER4, tcp_connect("::ffff:" PEER4, NULL));
	DENIED("UDP sendmsg to " PEER4, udp_send(PEER4));
	DENIED("UDP sendmsg to " PEER6, udp_send(PEER6));
	DENIED("send on the TCP connection from before", send(tcp, MARKER, sizeof(MARKER), 0));
	DENIED("write to the TCP connection from before", write(tcp, MARKER, sizeof(MARKER)));
	DENIED("send on the connected UDP socket from before",
	       send(udp, MARKER, sizeof(MARKER), 0));

	fflush(stdout);
	pid = fork();
	if (!pid) {
		execl("/proc/self/exe", "taint-test", "after-exec", NULL);
		_exit(127);
	}
	reap(pid, "the child");
	check(new_frames(&seen) == 0, "after the open: the peer got no datagram");
}

static void part_controls(void)
{
	pid_t pid;

	open_file(secret);
	check(state() == 0, "without arming: state %d after the labeled file", state());
	ALLOWED("without arming: TCP connect to " PEER4, tcp_connect(PEER4, NULL));

	REFUSED("arm with 2", EINVAL, prctl(PR_WARP_SET_TAINT_ENFORCE, 2, 0, 0, 0));
	REFUSED("taint without arming", EINVAL, prctl(PR_WARP_SET_TAINT_SECRET, 1, 0, 0, 0));

	arm();
	check(prctl(PR_GET_NO_NEW_PRIVS, 0, 0, 0, 0) == 1, "arming sets no_new_privs");
	open_file(plain);
	check(state() == ARMED, "armed: state %d after a file without a label", state());
	ALLOWED("armed: TCP connect to " PEER4, tcp_connect(PEER4, NULL));

	fflush(stdout);
	pid = fork();
	if (!pid) {
		open_file(overlaid);
		check(state() == TAINTED, "state %d after the file through overlayfs", state());
		exit(0);
	}
	reap(pid, "the child");
	check(state() == ARMED, "state %d in the parent of a tainted child", state());

	need(!prctl(PR_WARP_SET_TAINT_SECRET, 1, 0, 0, 0), "taint");
	check(state() == TAINTED, "state %d after PR_WARP_SET_TAINT_SECRET", state());
	DENIED("then TCP connect to " PEER4, tcp_connect(PEER4, NULL));
}

/* The owner may set and remove the label, but not once it is armed. */
static void part_label(void)
{
	int root = !strncmp(label, "security.", 9);

	if (!root)
		ALLOWED("the owner sets the label", setxattr(secret, label, "1", 1, 0));
	arm();
	DENIED("armed: remove the label", removexattr(secret, label));
	DENIED("armed: make the label empty", setxattr(secret, label, "", 0, 0));
	check(getxattr(secret, label, NULL, 0) == 1, "the label is still there");
}

static void *open_secret(void *unused)
{
	(void)unused;
	open_file(secret);
	return NULL;
}

static void *wait_forever(void *unused)
{
	pause();
	return unused;
}

static int clone_opens(void *unused)
{
	(void)unused;
	syscall(SYS_close, syscall(SYS_openat, AT_FDCWD, secret, O_RDONLY));
	return 0;
}

static void part_shared(void)
{
	char *stack = mmap(NULL, 65536, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	char *cat[] = { "taint-test", "open", (char *)secret, NULL };
	pthread_t thread;
	pid_t pid;

	arm();
	need(!posix_spawn(&pid, "/proc/self/exe", NULL, NULL, cat, environ), "posix_spawn");
	reap(pid, "the program");
	check(state() == ARMED, "state %d after a program from posix_spawn opened it", state());

	fflush(stdout);
	pid = fork();
	if (!pid) {
		need(!pthread_create(&thread, NULL, open_secret, NULL), "thread");
		pthread_join(thread, NULL);
		check(state() == TAINTED, "state %d after another thread opened it", state());
		DENIED("then TCP connect to " PEER4, tcp_connect(PEER4, NULL));
		exit(0);
	}
	reap(pid, "the threads");

	pid = clone(clone_opens, stack + 65536, CLONE_VM | SIGCHLD, NULL);
	reap(pid, "clone");
	check(state() == TAINTED, "state %d after a CLONE_VM process opened it", state());
	DENIED("then UDP sendmsg to " PEER4, udp_send(PEER4));
}

static void part_arm_threads(void)
{
	pthread_t thread;

	need(!pthread_create(&thread, NULL, wait_forever, NULL), "thread");
	REFUSED("arm with a second thread", EBUSY, prctl(PR_WARP_SET_TAINT_ENFORCE, 1, 0, 0, 0));
	check(state() == 0, "state %d after that", state());
}

/* A process that is not armed opens the file and passes the descriptor. */
static void part_descriptor(void)
{
	union { struct cmsghdr head; char space[CMSG_SPACE(sizeof(int))]; } control = {};
	char byte = 0;
	struct iovec iov = { &byte, 1 };
	struct msghdr msg = {
		.msg_iov = &iov, .msg_iovlen = 1,
		.msg_control = &control, .msg_controllen = sizeof(control),
	};
	int pair[2], fd;
	pid_t pid;

	need(!socketpair(AF_UNIX, SOCK_STREAM, 0, pair), "socketpair");
	fflush(stdout);
	pid = fork();
	if (!pid) {
		arm();
		need(recvmsg(pair[1], &msg, 0) == 1, "recvmsg");
		check(state() == TAINTED, "state %d after a descriptor of it arrived", state());
		exit(0);
	}
	fd = open(secret, O_RDONLY);
	control.head.cmsg_level = SOL_SOCKET;
	control.head.cmsg_type = SCM_RIGHTS;
	control.head.cmsg_len = CMSG_LEN(sizeof(int));
	memcpy(CMSG_DATA(&control.head), &fd, sizeof(fd));
	need(fd >= 0 && sendmsg(pair[0], &msg, 0) == 1, "sendmsg");
	reap(pid, "the receiver");
}

/* A worker thread of io_uring opens the file. */
static void part_io_uring(void)
{
	struct io_uring_params params = {};
	struct io_uring_sqe *sqe;
	unsigned int *array, *tail;
	int ring, opened;
	char *rings;

	arm();
	ring = syscall(SYS_io_uring_setup, 1, &params);
	need(ring >= 0, "io_uring_setup");
	rings = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE, ring,
		     IORING_OFF_SQ_RING);
	sqe = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE, ring,
		   IORING_OFF_SQES);
	need(rings != MAP_FAILED && (void *)sqe != MAP_FAILED, "io_uring mmap");
	sqe->opcode = IORING_OP_OPENAT;
	sqe->flags = IOSQE_ASYNC;
	sqe->fd = AT_FDCWD;
	sqe->addr = (unsigned long)secret;
	sqe->open_flags = O_RDONLY;
	array = (void *)(rings + params.sq_off.array);
	tail = (void *)(rings + params.sq_off.tail);
	array[0] = 0;
	__atomic_store_n(tail, 1, __ATOMIC_RELEASE);
	need(syscall(SYS_io_uring_enter, ring, 1, 1, IORING_ENTER_GETEVENTS, NULL, 0) == 1,
	     "io_uring_enter");
	opened = ((struct io_uring_cqe *)(rings + params.cq_off.cqes))->res;
	check(opened >= 0 && state() == TAINTED,
	      "state %d after a worker of io_uring opened it", state());
}

/* A message for host with one IP_PKTINFO that names the device. */
static void pktinfo(struct msghdr *msg, struct sockaddr_storage *to, const char *host,
		    char *control, size_t size)
{
	static struct iovec iov = { MARKER, sizeof(MARKER) };
	struct in_pktinfo info = { .ipi_ifindex = if_nametoindex(device) };
	struct cmsghdr *head;

	memset(msg, 0, sizeof(*msg));
	memset(control, 0, size);
	msg->msg_name = to;
	msg->msg_namelen = address(to, host);
	msg->msg_iov = &iov;
	msg->msg_iovlen = 1;
	msg->msg_control = control;
	msg->msg_controllen = CMSG_SPACE(sizeof(info));
	head = CMSG_FIRSTHDR(msg);
	head->cmsg_level = SOL_IP;
	head->cmsg_type = IP_PKTINFO;
	head->cmsg_len = CMSG_LEN(sizeof(info));
	memcpy(CMSG_DATA(head), &info, sizeof(info));
}

static ssize_t send_pktinfo(int fd)
{
	_Alignas(struct cmsghdr) char control[128];
	struct sockaddr_storage to;
	struct msghdr msg;

	pktinfo(&msg, &to, "127.0.0.1", control, sizeof(control));
	return sendmsg(fd, &msg, 0);
}

/* The first message has no ancillary data and the second one has. */
static int send_two(int fd)
{
	_Alignas(struct cmsghdr) char control[128];
	struct sockaddr_storage to;
	struct mmsghdr two[2] = {};

	pktinfo(&two[1].msg_hdr, &to, "127.0.0.1", control, sizeof(control));
	two[0] = two[1];
	two[0].msg_hdr.msg_control = NULL;
	two[0].msg_hdr.msg_controllen = 0;
	return sendmmsg(fd, two, 2, 0);
}

/*
 * Datagrams for a loopback address that reach the peer all the same: init lets
 * the peer answer ARP for 127.0.0.1, as any host on a LAN can. Each one is sent
 * before and after the taint, on a socket that was set up before.
 */
static void part_reroute(void)
{
	enum { BOUND, UNICAST_IF, PLAIN, ROUTED, CORKED, SOCKETS };
	struct {
		struct ipv6_sr_hdr head;
		struct in6_addr segments[2];
	} route = {};
	int fd[SOCKETS], index = htonl(if_nametoindex(device)), i;
	int seen = atomic_load(&shared->frames);
	int got;

	arm();
	for (i = 0; i < SOCKETS; i++)
		fd[i] = new_socket(i == ROUTED ? "::1" : "127.0.0.1", SOCK_DGRAM);
	need(!setsockopt(fd[BOUND], SOL_SOCKET, SO_BINDTODEVICE, device, strlen(device)),
	     "SO_BINDTODEVICE");
	need(!setsockopt(fd[UNICAST_IF], SOL_IP, IP_UNICAST_IF, &index, sizeof(index)),
	     "IP_UNICAST_IF");
	route.head.hdrlen = sizeof(route) / 8 - 1;
	route.head.type = 4;
	route.head.segments_left = route.head.first_segment = 1;
	inet_pton(AF_INET6, PEER6, &route.segments[1]);
	need(!setsockopt(fd[ROUTED], SOL_IPV6, IPV6_RTHDR, &route, sizeof(route)), "IPV6_RTHDR");

	need(send_on(fd[BOUND], "127.0.0.1", 0) > 0, "bound send");
	got = new_frames(&seen);
	check(got == 1, "before: SO_BINDTODEVICE: %d frame for 127.0.0.1 at the peer", got);
	need(send_on(fd[UNICAST_IF], "127.0.0.1", 0) > 0, "unicast interface send");
	got = new_frames(&seen);
	check(got == 1, "before: IP_UNICAST_IF: %d frame for 127.0.0.1 at the peer", got);
	need(send_pktinfo(fd[PLAIN]) > 0, "packet information send");
	got = new_frames(&seen);
	check(got == 1, "before: IP_PKTINFO: %d frame for 127.0.0.1 at the peer", got);
	need(send_two(fd[PLAIN]) == 2, "sendmmsg");
	got = new_frames(&seen);
	check(got == 1, "before: sendmmsg: %d frame for 127.0.0.1 at the peer", got);
	need(send_on(fd[ROUTED], "::1", 0) > 0, "routing header send");
	got = new_frames(&seen);
	check(got == 1, "before: IPV6_RTHDR: %d frame for ::1 at the peer", got);
	need(send_on(fd[CORKED], PEER4, MSG_MORE) > 0, "corked send");

	open_file(secret);
	DENIED("after: SO_BINDTODEVICE", send_on(fd[BOUND], "127.0.0.1", 0));
	DENIED("after: IP_UNICAST_IF", send_on(fd[UNICAST_IF], "127.0.0.1", 0));
	DENIED("after: IP_PKTINFO", send_pktinfo(fd[PLAIN]));
	got = send_two(fd[PLAIN]);
	check(got == 1, "after: sendmmsg sends %d of 2", got);
	DENIED("after: IPV6_RTHDR", send_on(fd[ROUTED], "::1", 0));
	DENIED("after: append for 127.0.0.1 to a corked datagram",
	       send_on(fd[CORKED], "127.0.0.1", 0));
	DENIED("after: TCP Fast Open to " PEER4,
	       send_on(new_socket(PEER4, SOCK_STREAM), PEER4, MSG_FASTOPEN));
	got = new_frames(&seen);
	check(got == 0, "after: %d frames at the peer", got);

	ALLOWED("after: corked datagram for 127.0.0.1", send_on(fd[PLAIN], "127.0.0.1", MSG_MORE));
	ALLOWED("after: its second part", send_on(fd[PLAIN], "127.0.0.1", 0));
}

static int unicast_if(int fd, int index)
{
	index = htonl(index);
	return setsockopt(fd, SOL_IP, IP_UNICAST_IF, &index, sizeof(index));
}

/* A UDP socket whose connection to 127.0.0.1 has a route through the device. */
static int cached_route(void)
{
	struct sockaddr_storage to;
	int fd = new_socket("127.0.0.1", SOCK_DGRAM);

	need(!unicast_if(fd, if_nametoindex(device)), "IP_UNICAST_IF");
	need(!connect(fd, (void *)&to, address(&to, "127.0.0.1")), "connect");
	return fd;
}

/*
 * connect() caches a route, and clearing IP_UNICAST_IF does not drop it. Of
 * three such sockets the first is cleared before the taint, the second one by a
 * process that is not tainted, and the third one by this process.
 */
static void part_cached_route(void)
{
	int before, other, self, remote, go[2], got;
	int seen = atomic_load(&shared->frames);
	struct sockaddr_storage to;
	char byte = 0;
	pid_t pid;

	arm();
	before = cached_route();
	other = cached_route();
	self = cached_route();
	remote = new_socket(PEER4, SOCK_DGRAM);
	need(!connect(remote, (void *)&to, address(&to, PEER4)), "connect");
	need(!unicast_if(before, 0), "clear IP_UNICAST_IF");
	need(send(before, MARKER, sizeof(MARKER), 0) > 0, "send");
	got = new_frames(&seen);
	check(got == 1, "before: IP_UNICAST_IF set and cleared: %d frame for 127.0.0.1 at the peer",
	      got);

	need(!pipe(go), "pipe");
	fflush(stdout);
	pid = fork();
	if (!pid) {
		need(read(go[0], &byte, 1) == 1, "wait for the taint");
		check(state() == ARMED, "state %d in the process that clears the second one",
		      state());
		ALLOWED("it clears IP_UNICAST_IF", unicast_if(other, 0));
		exit(0);
	}
	open_file(secret);
	need(write(go[1], &byte, 1) == 1, "write");
	reap(pid, "the other process");

	DENIED("after: send, IP_UNICAST_IF cleared before the taint",
	       send(before, MARKER, sizeof(MARKER), 0));
	DENIED("after: send, IP_UNICAST_IF cleared since by another process",
	       send(other, MARKER, sizeof(MARKER), 0));
	DENIED("after: clear IP_UNICAST_IF", unicast_if(self, 0));
	DENIED("after: send on that socket", send(self, MARKER, sizeof(MARKER), 0));
	got = new_frames(&seen);
	check(got == 0, "after: %d frames at the peer", got);

	ALLOWED("after: sendmsg to 127.0.0.1 on a socket with a remote peer",
		send_on(remote, "127.0.0.1", 0));
	ALLOWED("after: connect that socket to 127.0.0.1",
		connect(remote, (void *)&to, address(&to, "127.0.0.1")));
	ALLOWED("after: send on it", send(remote, MARKER, sizeof(MARKER), 0));
}

static atomic_int stop;

static void *toggle_unicast_if(void *arg)
{
	int fd = *(int *)arg, index = if_nametoindex(device);

	while (!atomic_load(&stop)) {
		unicast_if(fd, index);
		unicast_if(fd, 0);
	}
	return NULL;
}

/* No option that picks a device or a route can change under a send. */
static void part_options(void)
{
	static const struct {
		const char *name;
		int v6, level, option;
	} options[] = {
		{ "SO_BINDTODEVICE", 0, SOL_SOCKET, SO_BINDTODEVICE },
		{ "SO_BINDTOIFINDEX", 0, SOL_SOCKET, SO_BINDTOIFINDEX },
		{ "IP_UNICAST_IF", 0, SOL_IP, IP_UNICAST_IF },
		{ "IP_OPTIONS", 0, SOL_IP, IP_OPTIONS },
		{ "IPV6_UNICAST_IF", 1, SOL_IPV6, IPV6_UNICAST_IF },
		{ "IPV6_PKTINFO", 1, SOL_IPV6, IPV6_PKTINFO },
		{ "IPV6_RTHDR", 1, SOL_IPV6, IPV6_RTHDR },
		{ "IPV6_2292PKTOPTIONS", 1, SOL_IPV6, IPV6_2292PKTOPTIONS },
		{ "IPV6_FLOWLABEL_MGR", 1, SOL_IPV6, IPV6_FLOWLABEL_MGR },
		{ "IPV6_FLOWINFO_SEND", 1, SOL_IPV6, IPV6_FLOWINFO_SEND },
	};
	struct sockaddr_storage to;
	struct sockaddr_in6 *local = (void *)&to;
	int v4 = new_socket("127.0.0.1", SOCK_DGRAM);
	int v6 = new_socket("::1", SOCK_DGRAM);
	int seen = atomic_load(&shared->frames);
	int zero = 0, sent = 0, got;
	pthread_t thread;
	unsigned int i;

	arm();
	open_file(secret);
	for (i = 0; i < sizeof(options) / sizeof(options[0]); i++)
		DENIED(options[i].name, setsockopt(options[i].v6 ? v6 : v4, options[i].level,
						   options[i].option, &zero, sizeof(zero)));
	ALLOWED("SO_SNDBUF", setsockopt(v4, SOL_SOCKET, SO_SNDBUF, &(int){ 65536 }, sizeof(int)));
	address(&to, "fe80::1");
	local->sin6_scope_id = if_nametoindex(device);
	DENIED("bind to a link-local address of the device", bind(v6, (void *)&to, sizeof(*local)));
	address(&to, "::1");
	local->sin6_port = 0;
	ALLOWED("bind to ::1", bind(v6, (void *)&to, sizeof(*local)));

	need(!pthread_create(&thread, NULL, toggle_unicast_if, &v4), "thread");
	for (i = 0; i < SENDS; i++)
		sent += send_on(v4, "127.0.0.1", 0) > 0;
	atomic_store(&stop, 1);
	pthread_join(thread, NULL);
	got = new_frames(&seen);
	check(sent == SENDS && got == 0,
	      "IP_UNICAST_IF against send, %d times: %d sent, %d frames at the peer",
	      SENDS, sent, got);
}

static struct mmsghdr *messages;

static void *send_messages(void *arg)
{
	return (void *)(long)sendmmsg(*(int *)arg, messages, 2, 0);
}

/*
 * The second message of a sendmmsg() is on a page that is missing, so the call
 * waits for it after the first one is out. The secret is opened meanwhile. Both
 * messages have the same address.
 */
static void part_sendmmsg(void)
{
	struct iovec iov = { MARKER, sizeof(MARKER) };
	struct uffdio_api api = { .api = UFFD_API };
	struct uffdio_register missing = { .mode = UFFDIO_REGISTER_MODE_MISSING };
	struct uffdio_copy copy = {};
	size_t page = sysconf(_SC_PAGESIZE);
	int fd = new_socket(PEER4, SOCK_DGRAM);
	int seen = atomic_load(&shared->frames);
	struct sockaddr_storage to;
	struct uffd_msg event;
	pthread_t thread;
	void *sent;
	char *pages, *content;
	int faults, got;

	arm();
	pages = mmap(NULL, 2 * page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	content = mmap(NULL, page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	need(pages != MAP_FAILED && content != MAP_FAILED, "mmap");
	messages = (struct mmsghdr *)(pages + page) - 1;
	messages[0].msg_hdr = (struct msghdr){
		.msg_name = &to, .msg_namelen = address(&to, PEER4),
		.msg_iov = &iov, .msg_iovlen = 1,
	};
	memcpy(content, &messages[0], sizeof(messages[0]));

	faults = syscall(SYS_userfaultfd, O_CLOEXEC);
	need(faults >= 0 && !ioctl(faults, UFFDIO_API, &api), "userfaultfd");
	missing.range.start = (unsigned long)(pages + page);
	missing.range.len = page;
	need(!ioctl(faults, UFFDIO_REGISTER, &missing), "UFFDIO_REGISTER");

	need(!pthread_create(&thread, NULL, send_messages, &fd), "thread");
	need(read(faults, &event, sizeof(event)) == sizeof(event), "wait for the fault");
	got = new_frames(&seen);
	check(got == 1, "before: %d frame of a sendmmsg at the peer", got);
	open_file(secret);
	copy.dst = missing.range.start;
	copy.src = (unsigned long)content;
	copy.len = page;
	need(!ioctl(faults, UFFDIO_COPY, &copy), "UFFDIO_COPY");
	pthread_join(thread, &sent);
	check((long)sent == 1, "after: the sendmmsg sends %ld of 2", (long)sent);
	got = new_frames(&seen);
	check(got == 0, "after: %d frames at the peer", got);
}

static struct race {
	pthread_barrier_t barrier;
	atomic_int got;
	int delay;
} *race;

static void *race_open(void *unused)
{
	volatile int spin;
	char byte = 0;
	int fd;

	(void)unused;
	pthread_barrier_wait(&race->barrier);
	for (spin = 0; spin < race->delay; spin++)
		;
	fd = open(secret, O_RDONLY);
	if (read(fd, &byte, 1) == 1)
		atomic_store(&race->got, 1);
	return NULL;
}

/*
 * One thread forks while another one opens the file. A child whose memory has
 * the contents has to be tainted. The private memory below race is copied
 * first, which leaves time for the open.
 */
static void part_race(void)
{
	size_t size = 16 << 20;
	pthread_t thread;
	int i, has, clean;
	pid_t pid, child;

	for (i = 0; i < RACES; i++) {
		fflush(stdout);
		pid = fork();
		if (!pid) {
			race = mmap(NULL, 4096, PROT_READ | PROT_WRITE,
				    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
			memset(mmap(NULL, size, PROT_READ | PROT_WRITE,
				    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0), 1, size);
			race->delay = i % 100 * 200;
			pthread_barrier_init(&race->barrier, NULL, 2);
			arm();
			need(!pthread_create(&thread, NULL, race_open, NULL), "thread");
			pthread_barrier_wait(&race->barrier);
			child = fork();
			if (!child) {
				if (atomic_load(&race->got)) {
					atomic_fetch_add(&shared->child_has_secret, 1);
					if (state() != TAINTED)
						atomic_fetch_add(&shared->child_is_clean, 1);
				}
				_exit(0);
			}
			waitpid(child, NULL, 0);
			pthread_join(thread, NULL);
			_exit(0);
		}
		reap(pid, "a race");
	}
	has = atomic_load(&shared->child_has_secret);
	clean = atomic_load(&shared->child_is_clean);
	check(clean == 0, "fork against open, %d times: %d children had the contents, %d of them clean",
	      RACES, has, clean);
}

static void part_root(void)
{
	struct sockaddr_ll to = {
		.sll_family = AF_PACKET, .sll_ifindex = if_nametoindex(device), .sll_halen = 6,
	};
	int packets = socket(AF_PACKET, SOCK_DGRAM, htons(ETH_P_IP));

	need(packets >= 0, "packet socket");
	arm();
	open_file(secret);
	DENIED("root: TCP connect to " PEER4, tcp_connect(PEER4, NULL));
	DENIED("root: sendto on a packet socket",
	       sendto(packets, MARKER, sizeof(MARKER), 0, (void *)&to, sizeof(to)));
	DENIED("root: remove the label", removexattr(secret, label));
}

/* A raw socket with the protocol of UDP, which is not a UDP socket. */
static void part_raw(void)
{
	int corked = socket(AF_INET, SOCK_RAW, IPPROTO_UDP);
	int raw4 = socket(AF_INET, SOCK_RAW, IPPROTO_UDP);
	int raw6 = socket(AF_INET6, SOCK_RAW, IPPROTO_UDP);
	int seen = atomic_load(&shared->frames);
	struct sockaddr_storage to;
	struct sockaddr_in6 *v6 = (void *)&to;
	int got;

	need(corked >= 0 && raw4 >= 0 && raw6 >= 0, "raw socket");
	arm();
	need(send_on(raw4, PEER4, 0) > 0, "raw send");
	got = new_frames(&seen);
	check(got == 1, "before: raw: %d frame at the peer", got);
	need(send_on(corked, PEER4, MSG_MORE) > 0, "corked raw send");

	open_file(secret);
	DENIED("after: raw sendmsg to " PEER4, send_on(raw4, PEER4, 0));
	DENIED("after: append for 127.0.0.1 to a corked raw datagram",
	       send_on(corked, "127.0.0.1", 0));
	got = new_frames(&seen);
	check(got == 0, "after: %d frames at the peer", got);
	ALLOWED("after: raw sendmsg to 127.0.0.1", send_on(raw4, "127.0.0.1", 0));
	ALLOWED("after: corked raw datagram for 127.0.0.1", send_on(raw4, "127.0.0.1", MSG_MORE));
	ALLOWED("after: its second part", send_on(raw4, "127.0.0.1", 0));
	address(&to, "::1");
	v6->sin6_port = 0;
	ALLOWED("after: raw sendto ::1",
		sendto(raw6, MARKER, sizeof(MARKER), 0, (void *)&to, sizeof(*v6)));
}

static void run(const char *name, void (*part)(void), int root)
{
	pid_t pid;

	printf("--- %s\n", name);
	fflush(stdout);
	pid = fork();
	if (!pid) {
		if (!root)
			need(!setgroups(0, NULL) && !setresgid(1000, 1000, 1000) &&
			     !setresuid(1000, 1000, 1000), "become uid 1000");
		part();
		exit(0);
	}
	reap(pid, name);
}

int main(int argc, char **argv)
{
	int netns, failed;
	pid_t pid;

	shared = mmap(NULL, sizeof(*shared), PROT_READ | PROT_WRITE,
		      MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	if (argc == 2 && !strcmp(argv[1], "after-exec"))
		return after_exec() || atomic_load(&shared->failed);
	if (argc == 3 && !strcmp(argv[1], "open")) {
		open_file(argv[2]);
		return state() != TAINTED;
	}
	if (argc != 7) {
		fprintf(stderr, "usage: taint-test NETNS DEVICE LABEL FILE OVERLAID PLAIN\n");
		return 2;
	}
	netns = open(argv[1], O_RDONLY | O_CLOEXEC);
	need(netns >= 0, argv[1]);
	device = argv[2];
	label = argv[3];
	secret = argv[4];
	overlaid = argv[5];
	plain = argv[6];

	pid = fork();
	if (!pid)
		peer(netns);
	while (!atomic_load(&shared->ready) && !waitpid(pid, NULL, WNOHANG))
		usleep(10000);
	loopback_server();
	need(!setxattr(secret, label, "1", 1, 0), "set the label");

	run("arm, connect, open, connect, fork, exec", part_main, 0);
	run("what does not taint, and the arguments", part_controls, 0);
	run("the label", part_label, 0);
	run("threads and shared memory", part_shared, 0);
	run("arming with threads", part_arm_threads, 0);
	run("a descriptor from another process", part_descriptor, 0);
	run("io_uring", part_io_uring, 0);
	run("loopback addresses that leave the machine", part_reroute, 0);
	run("a route that connect cached", part_cached_route, 0);
	run("options that pick a device or a route", part_options, 0);
	run("sendmmsg against open", part_sendmmsg, 0);
	run("fork against open", part_race, 0);
	run("root", part_root, 1);
	run("root, raw sockets", part_raw, 1);

	kill(pid, SIGKILL);
	waitpid(pid, NULL, 0);
	need(!removexattr(secret, label), "remove the label");
	failed = atomic_load(&shared->failed);
	printf("%s: %d checks failed\n", label, failed);
	return failed != 0;
}
