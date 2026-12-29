/* Fill a CHOKe ring until an interior match wraps it, then wake the device.
 *
 * limit is 4. The low threshold is 1 packet and the weight log is 0, so
 * the average is the current length and a match starts at length 2. The
 * high threshold stays out of reach and the mark probability stays at the
 * smallest value CHOKe accepts, so RED itself does not drop. The anchor
 * flow is sent once and then left at the head. Later sends are either
 * that same second flow, which can drop an interior match, or a fresh
 * flow, which is admitted and grows the span.
 *
 * On the unpatched ring the span reaches the mask while packets remain,
 * and the next admit steps tail onto head. Dequeue then returns nothing.
 * On the patched ring the span is packed before that admit, and waking
 * the device delivers every queued packet, including the anchor.
 *
 *   choke-wrap
 *   CHOKE_SETUP_ONLY=1 choke-wrap
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/if_addr.h>
#include <linux/if_link.h>
#include <linux/neighbour.h>
#include <linux/netlink.h>
#include <linux/pkt_sched.h>
#include <linux/rtnetlink.h>
#include <linux/veth.h>
#include <net/if.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define RED_STAB_SIZE 256
#define QDISC_HANDLE 0x00010000u
#define LIMIT 4
#define QTH_MIN 1u
#define QTH_MAX 100000u
#define ANCHOR_PORT 10000
#define MATCH_PORT 20000
#define DST_PORT 9
#define MAX_STEPS 2000
#define RECV_MS 2000

enum kind {
	KIND_ANCHOR,
	KIND_MATCH,
	KIND_UNIQUE
};

struct state {
	unsigned int head, tail, qlen, span, mask, limit, matched, live;
	unsigned int txq, stopped, flags;
	char raw[256];
};

struct request {
	struct nlmsghdr nh;
	unsigned char body[1280];
};

static int seqno;

static void fail(const char *msg)
{
	printf("FAIL %s\n", msg);
	exit(1);
}

static void fail_errno(const char *msg)
{
	printf("FAIL %s: %s\n", msg, strerror(errno));
	exit(1);
}

static void add_nla(struct request *req, int type, const void *data, int len)
{
	struct nlattr *na;
	int aligned = NLA_ALIGN(NLA_HDRLEN + len);
	int start = NLMSG_ALIGN(req->nh.nlmsg_len);

	if (start + aligned > (int)sizeof(*req))
		fail("netlink message grew past the buffer");
	na = (struct nlattr *)((unsigned char *)req + start);
	memset(na, 0, (size_t)aligned);
	na->nla_type = type;
	na->nla_len = NLA_HDRLEN + len;
	if (len > 0)
		memcpy((unsigned char *)na + NLA_HDRLEN, data, (size_t)len);
	req->nh.nlmsg_len = start + aligned;
}

static int nest_begin(struct request *req, int type)
{
	int start = NLMSG_ALIGN(req->nh.nlmsg_len);

	add_nla(req, type | NLA_F_NESTED, NULL, 0);
	return start;
}

static void nest_end(struct request *req, int start)
{
	struct nlattr *na = (struct nlattr *)((unsigned char *)req + start);

	na->nla_len = req->nh.nlmsg_len - (unsigned int)start;
}

static void req_init(struct request *req, int type, int flags, int hdrlen)
{
	memset(req, 0, sizeof(*req));
	req->nh.nlmsg_len = NLMSG_LENGTH(hdrlen);
	req->nh.nlmsg_type = type;
	req->nh.nlmsg_flags = flags;
	req->nh.nlmsg_seq = ++seqno;
}

static int nl_open(void)
{
	struct sockaddr_nl local;
	int fd;

	fd = socket(AF_NETLINK, SOCK_RAW, NETLINK_ROUTE);
	if (fd < 0)
		fail_errno("netlink socket");
	memset(&local, 0, sizeof(local));
	local.nl_family = AF_NETLINK;
	if (bind(fd, (struct sockaddr *)&local, sizeof(local)) < 0)
		fail_errno("netlink bind");
	return fd;
}

static void nl_talk(int fd, struct request *req, int allow_nodev)
{
	struct sockaddr_nl addr;
	struct iovec iov;
	struct msghdr msg;
	char buf[8192];
	int len;

	memset(&addr, 0, sizeof(addr));
	addr.nl_family = AF_NETLINK;
	memset(&msg, 0, sizeof(msg));
	iov.iov_base = req;
	iov.iov_len = req->nh.nlmsg_len;
	msg.msg_name = &addr;
	msg.msg_namelen = sizeof(addr);
	msg.msg_iov = &iov;
	msg.msg_iovlen = 1;
	if (sendmsg(fd, &msg, 0) < 0)
		fail_errno("netlink send");
	for (;;) {
		struct nlmsghdr *nh;

		iov.iov_base = buf;
		iov.iov_len = sizeof(buf);
		len = recvmsg(fd, &msg, 0);
		if (len < 0) {
			if (errno == EINTR)
				continue;
			fail_errno("netlink recv");
		}
		if (len == 0)
			fail("netlink eof");
		if (msg.msg_flags & MSG_TRUNC)
			fail("netlink truncated");
		for (nh = (struct nlmsghdr *)buf; NLMSG_OK(nh, (unsigned int)len);
		     nh = NLMSG_NEXT(nh, len)) {
			struct nlmsgerr *err;

			if (nh->nlmsg_seq != req->nh.nlmsg_seq)
				continue;
			if (nh->nlmsg_type == NLMSG_DONE)
				return;
			if (nh->nlmsg_type != NLMSG_ERROR)
				continue;
			if (nh->nlmsg_len < NLMSG_LENGTH(sizeof(*err)))
				fail("short netlink error");
			err = NLMSG_DATA(nh);
			if (err->error == 0)
				return;
			if (allow_nodev && err->error == -ENODEV)
				return;
			errno = -err->error;
			printf("FAIL netlink type %d: %s\n", req->nh.nlmsg_type,
			       strerror(errno));
			exit(1);
		}
	}
}

static void delete_veth(int fd)
{
	struct request req;
	struct ifinfomsg *ifi;

	if (if_nametoindex("veth0") == 0)
		return;
	req_init(&req, RTM_DELLINK, NLM_F_REQUEST | NLM_F_ACK,
		 (int)sizeof(*ifi));
	ifi = NLMSG_DATA(&req.nh);
	ifi->ifi_family = AF_UNSPEC;
	ifi->ifi_index = (int)if_nametoindex("veth0");
	nl_talk(fd, &req, 1);
}

static void add_ifname(struct request *req, const char *name)
{
	add_nla(req, IFLA_IFNAME, name, (int)strlen(name) + 1);
}

static void create_veth(int fd)
{
	struct request req;
	struct ifinfomsg *ifi;
	int link, data, peer;
	uint32_t one = 1;
	const unsigned char mac0[6] = { 0x02, 0, 0, 0, 0, 0x01 };
	const unsigned char mac1[6] = { 0x02, 0, 0, 0, 0, 0x02 };
	const char kind[] = "veth";

	req_init(&req, RTM_NEWLINK,
		 NLM_F_REQUEST | NLM_F_ACK | NLM_F_CREATE | NLM_F_EXCL,
		 (int)sizeof(*ifi));
	ifi = NLMSG_DATA(&req.nh);
	ifi->ifi_family = AF_UNSPEC;
	add_ifname(&req, "veth0");
	add_nla(&req, IFLA_ADDRESS, mac0, 6);
	/* One queue, so CHOKe is TCQ_F_ONETXQUEUE and a stopped queue
	 * holds every packet in the ring. The default is one queue per CPU.
	 */
	add_nla(&req, IFLA_NUM_TX_QUEUES, &one, (int)sizeof(one));
	add_nla(&req, IFLA_NUM_RX_QUEUES, &one, (int)sizeof(one));
	link = nest_begin(&req, IFLA_LINKINFO);
	add_nla(&req, IFLA_INFO_KIND, kind, (int)sizeof(kind));
	data = nest_begin(&req, IFLA_INFO_DATA);
	peer = nest_begin(&req, VETH_INFO_PEER);
	if (req.nh.nlmsg_len + sizeof(*ifi) > sizeof(req))
		fail("peer header does not fit");
	/* The peer attribute starts with an ifinfomsg, then its name. */
	memset((unsigned char *)&req + req.nh.nlmsg_len, 0, sizeof(*ifi));
	req.nh.nlmsg_len += sizeof(*ifi);
	add_ifname(&req, "veth1");
	add_nla(&req, IFLA_ADDRESS, mac1, 6);
	add_nla(&req, IFLA_NUM_TX_QUEUES, &one, (int)sizeof(one));
	add_nla(&req, IFLA_NUM_RX_QUEUES, &one, (int)sizeof(one));
	nest_end(&req, peer);
	nest_end(&req, data);
	nest_end(&req, link);
	nl_talk(fd, &req, 0);
}

static void add_addr(int fd, const char *name, uint32_t be_addr)
{
	struct request req;
	struct ifaddrmsg *ifa;
	unsigned int index = if_nametoindex(name);

	if (index == 0)
		fail("interface is missing");
	req_init(&req, RTM_NEWADDR,
		 NLM_F_REQUEST | NLM_F_ACK | NLM_F_CREATE | NLM_F_EXCL,
		 (int)sizeof(*ifa));
	ifa = NLMSG_DATA(&req.nh);
	ifa->ifa_family = AF_INET;
	ifa->ifa_prefixlen = 24;
	ifa->ifa_index = index;
	ifa->ifa_scope = RT_SCOPE_UNIVERSE;
	add_nla(&req, IFA_LOCAL, &be_addr, 4);
	add_nla(&req, IFA_ADDRESS, &be_addr, 4);
	nl_talk(fd, &req, 0);
}

static void set_up(int fd, const char *name)
{
	struct request req;
	struct ifinfomsg *ifi;
	unsigned int index = if_nametoindex(name);

	if (index == 0)
		fail("interface is missing");
	req_init(&req, RTM_NEWLINK, NLM_F_REQUEST | NLM_F_ACK, (int)sizeof(*ifi));
	ifi = NLMSG_DATA(&req.nh);
	ifi->ifi_family = AF_UNSPEC;
	ifi->ifi_index = (int)index;
	ifi->ifi_flags = IFF_UP;
	ifi->ifi_change = IFF_UP;
	nl_talk(fd, &req, 0);
}

static void add_choke(int fd)
{
	struct request req;
	struct tcmsg *tc;
	struct tc_red_qopt opt;
	unsigned char stab[RED_STAB_SIZE];
	uint32_t max_p = 1;
	unsigned int index = if_nametoindex("veth0");
	int options;
	const char kind[] = "choke";

	if (index == 0)
		fail("veth0 is missing");
	memset(&opt, 0, sizeof(opt));
	memset(stab, 0, sizeof(stab));
	opt.limit = LIMIT;
	opt.qth_min = QTH_MIN;
	opt.qth_max = QTH_MAX;
	opt.Wlog = 0;
	opt.Plog = 31;
	opt.Scell_log = 0;
	opt.flags = 0;
	req_init(&req, RTM_NEWQDISC,
		 NLM_F_REQUEST | NLM_F_ACK | NLM_F_CREATE | NLM_F_REPLACE,
		 (int)sizeof(*tc));
	tc = NLMSG_DATA(&req.nh);
	tc->tcm_family = AF_UNSPEC;
	tc->tcm_ifindex = (int)index;
	tc->tcm_parent = TC_H_ROOT;
	tc->tcm_handle = QDISC_HANDLE;
	add_nla(&req, TCA_KIND, kind, (int)sizeof(kind));
	options = nest_begin(&req, TCA_OPTIONS);
	add_nla(&req, TCA_CHOKE_PARMS, &opt, (int)sizeof(opt));
	add_nla(&req, TCA_CHOKE_STAB, stab, RED_STAB_SIZE);
	add_nla(&req, TCA_CHOKE_MAX_P, &max_p, (int)sizeof(max_p));
	nest_end(&req, options);
	nl_talk(fd, &req, 0);
}

static void write_sysctl(const char *path, const char *value)
{
	int fd = open(path, O_WRONLY);
	size_t len = strlen(value);

	if (fd < 0) {
		if (errno == ENOENT)
			return;
		fail_errno(path);
	}
	if (write(fd, value, len) != (ssize_t)len)
		fail_errno(path);
	close(fd);
}

static void add_neigh(int fd, const char *name, uint32_t be_addr,
		      const unsigned char mac[6])
{
	struct request req;
	struct ndmsg *ndm;
	unsigned int index = if_nametoindex(name);

	if (index == 0)
		fail("interface is missing");
	req_init(&req, RTM_NEWNEIGH,
		 NLM_F_REQUEST | NLM_F_ACK | NLM_F_CREATE | NLM_F_REPLACE,
		 (int)sizeof(*ndm));
	ndm = NLMSG_DATA(&req.nh);
	ndm->ndm_family = AF_INET;
	ndm->ndm_ifindex = (int)index;
	ndm->ndm_state = NUD_PERMANENT;
	ndm->ndm_type = RTN_UNICAST;
	add_nla(&req, NDA_DST, &be_addr, 4);
	add_nla(&req, NDA_LLADDR, mac, 6);
	nl_talk(fd, &req, 0);
}

static void setup_net(int fd)
{
	uint32_t a, b;

	/* No router solicitation or duplicate-address probe in the ring. */
	write_sysctl("/proc/sys/net/ipv6/conf/default/disable_ipv6", "1");
	write_sysctl("/proc/sys/net/ipv6/conf/all/disable_ipv6", "1");
	delete_veth(fd);
	create_veth(fd);
	if (inet_pton(AF_INET, "10.0.0.1", &a) != 1 ||
	    inet_pton(AF_INET, "10.0.0.2", &b) != 1)
		fail("address parse");
	add_addr(fd, "veth0", a);
	add_addr(fd, "veth1", b);
	{
		const unsigned char mac0[6] = { 0x02, 0, 0, 0, 0, 0x01 };
		const unsigned char mac1[6] = { 0x02, 0, 0, 0, 0, 0x02 };

		/* A missing neighbor queues later UDP outside the qdisc. */
		add_neigh(fd, "veth0", b, mac1);
		add_neigh(fd, "veth1", a, mac0);
	}
	set_up(fd, "veth0");
	set_up(fd, "veth1");
	add_choke(fd);
	write_sysctl("/proc/sys/net/ipv4/conf/all/rp_filter", "0");
	write_sysctl("/proc/sys/net/ipv4/conf/veth0/rp_filter", "0");
	write_sysctl("/proc/sys/net/ipv4/conf/veth1/rp_filter", "0");
	/* The peer sees a source address that is local on veth0. */
	write_sysctl("/proc/sys/net/ipv4/conf/all/accept_local", "1");
	write_sysctl("/proc/sys/net/ipv4/conf/veth0/accept_local", "1");
	write_sysctl("/proc/sys/net/ipv4/conf/veth1/accept_local", "1");
}

static void proc_cmd(const char *cmd)
{
	int fd = open("/proc/choke-ring", O_WRONLY);
	size_t len = strlen(cmd);

	if (fd < 0)
		fail_errno("open choke-ring");
	if (write(fd, cmd, len) != (ssize_t)len)
		fail_errno(cmd);
	close(fd);
}

static void read_state(struct state *st)
{
	char buf[256];
	int fd, n;

	fd = open("/proc/choke-ring", O_RDONLY);
	if (fd < 0)
		fail_errno("read choke-ring");
	n = read(fd, buf, sizeof(buf) - 1);
	if (n < 0)
		fail_errno("read choke-ring");
	close(fd);
	buf[n] = 0;
	snprintf(st->raw, sizeof(st->raw), "%s", buf);
	if (strncmp(buf, "error", 5) == 0)
		fail(buf);
	if (sscanf(buf,
		   "head=%u tail=%u qlen=%u span=%u mask=%u limit=%u matched=%u live=%u txq=%u stopped=%u flags=%u",
		   &st->head, &st->tail, &st->qlen, &st->span, &st->mask,
		   &st->limit, &st->matched, &st->live, &st->txq, &st->stopped,
		   &st->flags) != 11)
		fail(buf);
}

static int udp_bind(const char *dev, uint32_t be_addr, uint16_t port)
{
	int fd, one = 1;
	struct sockaddr_in sa;

	fd = socket(AF_INET, SOCK_DGRAM, 0);
	if (fd < 0)
		fail_errno("socket");
	if (setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, dev, strlen(dev) + 1) < 0)
		fail_errno("bindtodevice");
	if (setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one)) < 0)
		fail_errno("reuseaddr");
	/* veth forwards a partial checksum unchanged, and the peer drops it.
	 * A zero checksum is valid for IPv4 UDP and is stored before the qdisc.
	 */
	if (setsockopt(fd, SOL_SOCKET, SO_NO_CHECK, &one, sizeof(one)) < 0)
		fail_errno("nocheck");
	memset(&sa, 0, sizeof(sa));
	sa.sin_family = AF_INET;
	sa.sin_port = htons(port);
	sa.sin_addr.s_addr = be_addr;
	if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0)
		fail_errno("bind");
	return fd;
}

static void send_one(int fd, char payload)
{
	struct sockaddr_in dst;
	ssize_t n;

	memset(&dst, 0, sizeof(dst));
	dst.sin_family = AF_INET;
	dst.sin_port = htons(DST_PORT);
	dst.sin_addr.s_addr = htonl(0x0a000002);
	n = sendto(fd, &payload, 1, 0, (struct sockaddr *)&dst, sizeof(dst));
	if (n == 1)
		return;
	if (n < 0 && (errno == ENOBUFS || errno == EAGAIN))
		return;
	fail_errno("sendto");
}

static uint16_t unique_port = 30000;

static int fresh_unique(uint32_t local)
{
	uint16_t port = unique_port;

	/* A fresh source port is a fresh flow. Reusing an ephemeral port
	 * would match a packet that is still sitting in the ring.
	 */
	if (port < 30000)
		fail("unique ports exhausted");
	unique_port++;
	return udp_bind("veth0", local, port);
}

static const char *kernel_tag(void)
{
	char buf[512];
	int fd, n;
	char *p;

	fd = open("/proc/cmdline", O_RDONLY);
	if (fd < 0)
		fail_errno("cmdline");
	n = read(fd, buf, sizeof(buf) - 1);
	if (n < 0)
		fail_errno("cmdline");
	close(fd);
	buf[n] = 0;
	p = strstr(buf, "choke.kernel=");
	if (!p)
		fail("cmdline has no choke.kernel");
	p += strlen("choke.kernel=");
	if (strncmp(p, "old", 3) == 0)
		return "old";
	if (strncmp(p, "new", 3) == 0)
		return "new";
	fail("choke.kernel is not old or new");
	return "";
}

static long elapsed_ms(const struct timespec *start)
{
	struct timespec now;

	clock_gettime(CLOCK_MONOTONIC, &now);
	return (now.tv_sec - start->tv_sec) * 1000 +
	       (now.tv_nsec - start->tv_nsec) / 1000000;
}

static void receive(unsigned int expect, unsigned int *delivered,
		    unsigned int *anchor)
{
	uint32_t local;
	int fd;
	struct timespec start;

	inet_pton(AF_INET, "10.0.0.2", &local);
	fd = udp_bind("veth1", local, DST_PORT);
	proc_cmd("wake");
	clock_gettime(CLOCK_MONOTONIC, &start);
	*delivered = 0;
	*anchor = 0;
	while (elapsed_ms(&start) < RECV_MS) {
		struct pollfd pfd;
		int wait, pr;
		long left = RECV_MS - elapsed_ms(&start);

		if (left < 1)
			break;
		wait = left > 1000000 ? 1000000 : (int)left;
		pfd.fd = fd;
		pfd.events = POLLIN;
		pr = poll(&pfd, 1, wait);
		if (pr < 0) {
			if (errno == EINTR)
				continue;
			fail_errno("poll");
		}
		if (pr == 0)
			break;
		for (;;) {
			char byte;
			ssize_t n = recv(fd, &byte, 1, MSG_DONTWAIT);

			if (n < 0) {
				if (errno == EAGAIN || errno == EWOULDBLOCK)
					break;
				fail_errno("recv");
			}
			if (n == 0)
				break;
			(*delivered)++;
			if (byte == 'A')
				(*anchor)++;
		}
		if (expect > 0 && *delivered >= expect)
			break;
	}
	close(fd);
}

static void note_change(enum kind kind, const struct state *prev,
			const struct state *cur, unsigned int *m_count)
{
	unsigned int matched_delta, qlen;

	if (cur->live != cur->qlen) {
		printf("FAIL live count does not match qlen\n%s%s", prev->raw,
		       cur->raw);
		exit(1);
	}
	if (cur->limit != LIMIT)
		fail("limit changed");
	if (cur->matched < prev->matched)
		fail("matched went backwards");
	matched_delta = cur->matched - prev->matched;
	qlen = prev->qlen;
	if (kind == KIND_ANCHOR || kind == KIND_UNIQUE) {
		if (matched_delta != 0)
			fail(prev->raw);
		if (qlen < cur->limit && cur->qlen != qlen + 1) {
			printf("FAIL packet was not admitted\n%s%s", prev->raw, cur->raw);
			exit(1);
		}
		if (qlen >= cur->limit && cur->qlen != qlen)
			fail("drop changed qlen");
		return;
	}
	if (matched_delta > 0) {
		if (*m_count < matched_delta)
			fail("match drop with no match packet queued");
		*m_count -= matched_delta;
		return;
	}
	if (cur->qlen == qlen + 1) {
		(*m_count)++;
		return;
	}
	if (cur->qlen == qlen && qlen >= cur->limit)
		return;
	printf("FAIL match send had no effect\n%s%s", prev->raw, cur->raw);
	exit(1);
}

static void run_test(void)
{
	struct state cur, prev, snap;
	unsigned int m_count = 0, delivered = 0, anchor = 0, steps = 0;
	unsigned int origin;
	int wrapped = 0, compress = 0;
	int anchor_fd, match_fd, ufd;
	uint32_t local;
	const char *tag;
	enum kind kind;

	tag = kernel_tag();
	proc_cmd("stop");
	read_state(&cur);
	if (cur.qlen != 0 || cur.head != cur.tail || cur.span != 0)
		fail("ring did not start empty");
	if (cur.limit != LIMIT)
		fail("limit is not 4");
	if (cur.mask != 7 && cur.mask != 15)
		fail("mask is not 7 or 15");
	if (cur.live != 0)
		fail("empty ring has a live packet");
	if (cur.txq != 1 || cur.stopped != 1 || (cur.flags & 0x10) == 0) {
		printf("FAIL queue is not held: %s", cur.raw);
		exit(1);
	}
	origin = cur.head;
	inet_pton(AF_INET, "10.0.0.1", &local);
	anchor_fd = udp_bind("veth0", local, ANCHOR_PORT);
	match_fd = udp_bind("veth0", local, MATCH_PORT);
	while (steps < MAX_STEPS && !wrapped && !compress) {
		prev = cur;
		if (cur.qlen == 0)
			kind = KIND_ANCHOR;
		else if (m_count < 2 && cur.qlen < cur.limit)
			kind = KIND_MATCH;
		else if (cur.qlen < cur.limit)
			kind = KIND_UNIQUE;
		else
			kind = KIND_MATCH;
		if (kind == KIND_ANCHOR)
			send_one(anchor_fd, 'A');
		else if (kind == KIND_MATCH)
			send_one(match_fd, 'M');
		else {
			ufd = fresh_unique(local);
			send_one(ufd, 'U');
			close(ufd);
		}
		read_state(&cur);
		note_change(kind, &prev, &cur, &m_count);
		if (cur.head != origin)
			fail("head moved");
		steps++;
		if (cur.head == cur.tail && cur.qlen > 0)
			wrapped = 1;
		else if (cur.span < prev.span)
			compress = 1;
	}
	snap = cur;
	if (!wrapped && !compress)
		fail("ring did not wrap or compress");
	if (snap.matched < 4)
		fail("too few interior matches");
	if (snap.qlen == 0)
		fail("queue is empty");
	receive(snap.qlen, &delivered, &anchor);
	printf("choke-ring-wrap: result kernel=%s head=%u tail=%u qlen=%u span=%u mask=%u limit=%u matched=%u live=%u delivered=%u wrapped=%d compress=%d anchor=%u steps=%u\n",
	       tag, snap.head, snap.tail, snap.qlen, snap.span, snap.mask,
	       snap.limit, snap.matched, snap.live, delivered, wrapped,
	       compress, anchor, steps);
	fflush(stdout);
	close(anchor_fd);
	close(match_fd);
}

int main(void)
{
	int fd = nl_open();

	setup_net(fd);
	if (getenv("CHOKE_SETUP_ONLY")) {
		delete_veth(fd);
		printf("choke setup ok\n");
		close(fd);
		return 0;
	}
	close(fd);
	run_test();
	return 0;
}
