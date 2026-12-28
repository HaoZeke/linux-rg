/* Change a netem qdisc with an empty size table.
 *
 * Enter a user and network namespace, the same shape as unshare -Urn.
 * Add netem on lo with a delay of 20 ms, then send one RTM_NEWQDISC that
 * sets the delay to 100 ms and carries an empty TCA_STAB. The call must
 * return -EINVAL. Without the size-table check the dump then shows
 * 100 ms. With the check it still shows 20 ms. No packet is sent.
 *
 *   qdisc-stab old
 *   qdisc-stab new
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <linux/netlink.h>
#include <linux/pkt_sched.h>
#include <linux/rtnetlink.h>
#include <net/if.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

/* Userspace netlink.h has the sizes. The walkers live in kernel headers. */
static int attr_ok(const struct nlattr *nla, int remaining)
{
	return remaining >= (int)sizeof(*nla) &&
	       nla->nla_len >= sizeof(*nla) &&
	       nla->nla_len <= (unsigned int)remaining;
}

static struct nlattr *attr_next(const struct nlattr *nla, int *remaining)
{
	int totlen = NLA_ALIGN(nla->nla_len);

	*remaining -= totlen;
	return (struct nlattr *)((unsigned char *)nla + totlen);
}

static int attr_len(const struct nlattr *nla)
{
	return nla->nla_len - NLA_HDRLEN;
}

static void *attr_data(const struct nlattr *nla)
{
	return (unsigned char *)nla + NLA_HDRLEN;
}

#define QDISC_HANDLE 0x00010000u
#define NS_20MS 20000000LL
#define NS_100MS 100000000LL
#define PSCHED_SHIFT 6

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

struct request {
	struct nlmsghdr nh;
	struct tcmsg tc;
	unsigned char buf[512];
};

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

static void begin(struct request *req, int type, int flags, int ifindex,
		  int with_handle)
{
	memset(req, 0, sizeof(*req));
	req->nh.nlmsg_len = NLMSG_LENGTH(sizeof(struct tcmsg));
	req->nh.nlmsg_type = type;
	req->nh.nlmsg_flags = flags;
	req->nh.nlmsg_seq = ++seqno;
	req->tc.tcm_family = AF_UNSPEC;
	req->tc.tcm_ifindex = ifindex;
	req->tc.tcm_parent = TC_H_ROOT;
	if (with_handle)
		req->tc.tcm_handle = QDISC_HANDLE;
}

static void add_netem(struct request *req, long long ns)
{
	struct tc_netem_qopt qopt;
	const char kind[] = "netem";

	memset(&qopt, 0, sizeof(qopt));
	qopt.limit = 1000;
	qopt.latency = (uint32_t)(ns >> PSCHED_SHIFT);
	add_nla(req, TCA_KIND, kind, (int)sizeof(kind));
	add_nla(req, TCA_OPTIONS, &qopt, (int)sizeof(qopt));
}

static void add_empty_stab(struct request *req)
{
	add_nla(req, TCA_STAB | NLA_F_NESTED, NULL, 0);
}

static long long lo_tx_packets(void)
{
	FILE *f = fopen("/proc/net/dev", "r");
	char line[512];
	long long tx = -1;

	if (!f)
		fail_errno("open /proc/net/dev");
	while (fgets(line, sizeof(line), f)) {
		char *p = strstr(line, "lo:");
		unsigned long long rxb, rxp, rxe, rxd, rxf, rxfr, rxc, rxm;
		unsigned long long txb, txp;

		if (!p)
			continue;
		if (sscanf(p,
			   "lo:%llu %llu %llu %llu %llu %llu %llu %llu %llu %llu",
			   &rxb, &rxp, &rxe, &rxd, &rxf, &rxfr, &rxc, &rxm,
			   &txb, &txp) == 10)
			tx = (long long)txp;
	}
	fclose(f);
	if (tx < 0)
		fail("lo is missing from /proc/net/dev");
	return tx;
}

static int parse_netem_ns(struct nlmsghdr *nh, int ifindex, long long *ns)
{
	struct tcmsg *tcm = NLMSG_DATA(nh);
	struct nlattr *nla;
	int rem;
	int is_netem = 0;
	int saw_ns = 0;
	long long found = 0;

	if (tcm->tcm_ifindex != ifindex)
		return 0;
	nla = (struct nlattr *)((unsigned char *)tcm + NLMSG_ALIGN(sizeof(*tcm)));
	rem = nh->nlmsg_len - NLMSG_LENGTH(sizeof(*tcm));
	for (; attr_ok(nla, rem); nla = attr_next(nla, &rem)) {
		int type = nla->nla_type & NLA_TYPE_MASK;
		unsigned char *payload;
		int plen;
		int off;
		struct nlattr *inner;
		int irem;

		if (type == TCA_KIND) {
			if (attr_len(nla) >= 5 &&
			    memcmp(attr_data(nla), "netem", 5) == 0)
				is_netem = 1;
			continue;
		}
		if (type != TCA_OPTIONS)
			continue;
		if (attr_len(nla) < (int)sizeof(struct tc_netem_qopt))
			continue;
		payload = attr_data(nla);
		plen = attr_len(nla);
		found = (long long)((struct tc_netem_qopt *)payload)->latency << PSCHED_SHIFT;
		saw_ns = 1;
		off = NLA_ALIGN(sizeof(struct tc_netem_qopt));
		inner = (struct nlattr *)(payload + off);
		irem = plen - off;
		for (; attr_ok(inner, irem); inner = attr_next(inner, &irem)) {
			if ((inner->nla_type & NLA_TYPE_MASK) != TCA_NETEM_LATENCY64)
				continue;
			if (attr_len(inner) < (int)sizeof(int64_t))
				fail("TCA_NETEM_LATENCY64 is short");
			memcpy(&found, attr_data(inner), sizeof(found));
			saw_ns = 1;
		}
	}
	if (!is_netem || !saw_ns)
		return 0;
	*ns = found;
	return 1;
}

static void exchange(int fd, struct request *req, int dump, int ifindex,
		     int *err_out, long long *latency)
{
	struct sockaddr_nl kernel = { .nl_family = AF_NETLINK };
	struct iovec iov = {
		.iov_base = req,
		.iov_len = req->nh.nlmsg_len,
	};
	struct msghdr msg = {
		.msg_name = &kernel,
		.msg_namelen = sizeof(kernel),
		.msg_iov = &iov,
		.msg_iovlen = 1,
	};
	int saw_netem = 0;

	*err_out = 1;
	*latency = -1;
	if (sendmsg(fd, &msg, 0) < 0)
		fail_errno("sendmsg");
	for (;;) {
		unsigned char buf[65536];
		int n;
		struct nlmsghdr *nh;

		n = (int)recv(fd, buf, sizeof(buf), 0);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			fail_errno("recv");
		}
		if (n == 0)
			fail("netlink closed the socket");
		for (nh = (struct nlmsghdr *)buf; NLMSG_OK(nh, n);
		     nh = NLMSG_NEXT(nh, n)) {
			long long ns;

			if (nh->nlmsg_seq != req->nh.nlmsg_seq && nh->nlmsg_seq != 0)
				continue;
			if (nh->nlmsg_type == NLMSG_ERROR) {
				struct nlmsgerr *err = NLMSG_DATA(nh);

				*err_out = err->error;
				if (!dump)
					return;
				continue;
			}
			if (nh->nlmsg_type == NLMSG_DONE) {
				if (*err_out == 1)
					*err_out = 0;
				return;
			}
			if (!dump || nh->nlmsg_type != RTM_NEWQDISC)
				continue;
			if (!parse_netem_ns(nh, ifindex, &ns))
				continue;
			if (saw_netem && *latency != ns)
				fail("one dump reported two netem delays");
			*latency = ns;
			saw_netem = 1;
		}
	}
}

static void bring_lo_up(void)
{
	struct ifreq ifr;
	int fd = socket(AF_INET, SOCK_DGRAM, 0);

	if (fd < 0)
		fail_errno("inet socket");
	memset(&ifr, 0, sizeof(ifr));
	memcpy(ifr.ifr_name, "lo", 3);
	if (ioctl(fd, SIOCGIFFLAGS, &ifr) != 0)
		fail_errno("read lo flags");
	ifr.ifr_flags |= IFF_UP;
	if (ioctl(fd, SIOCSIFFLAGS, &ifr) != 0)
		fail_errno("set lo up");
	close(fd);
}

static void write_exact(const char *path, const char *text)
{
	size_t len = strlen(text);
	int fd = open(path, O_WRONLY);
	ssize_t n;

	if (fd < 0)
		fail_errno(path);
	n = write(fd, text, len);
	if (n < 0)
		fail_errno(path);
	if ((size_t)n != len)
		fail(path);
	if (close(fd) != 0)
		fail_errno(path);
}

/* Root in the caller's namespace. Map that root to root, then open a
 * network namespace that contains only lo. Same result as unshare -Urn.
 */
static void enter_private_net(void)
{
	if (unshare(CLONE_NEWUSER) != 0)
		fail_errno("unshare user");
	write_exact("/proc/self/setgroups", "deny");
	write_exact("/proc/self/uid_map", "0 0 1\n");
	write_exact("/proc/self/gid_map", "0 0 1\n");
	if (unshare(CLONE_NEWNET) != 0)
		fail_errno("unshare net");
	printf("unshare -Urn\n");
}

static int netlink_open(void)
{
	struct sockaddr_nl local = { .nl_family = AF_NETLINK };
	struct timeval tv = { .tv_sec = 5 };
	int fd = socket(AF_NETLINK, SOCK_RAW, NETLINK_ROUTE);

	if (fd < 0)
		fail_errno("netlink socket");
	if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) != 0)
		fail_errno("receive timeout");
	if (bind(fd, (struct sockaddr *)&local, sizeof(local)) != 0)
		fail_errno("bind");
	return fd;
}

static long long expect_dump_ns(const char *kernel)
{
	if (strcmp(kernel, "old") == 0)
		return NS_100MS;
	if (strcmp(kernel, "new") == 0)
		return NS_20MS;
	fail("kernel argument must be old or new");
	return 0;
}

int main(int argc, char **argv)
{
	const char *kernel;
	long long want;
	long long tx_before, tx_after;
	long long setup_ns = -1, dump_ns = -1;
	int change_errno = 1;
	int setup_errno = 1;
	int fd, ifindex;
	struct request req;
	int bad = 0;

	if (argc != 2)
		fail("usage: qdisc-stab old|new");
	kernel = argv[1];
	want = expect_dump_ns(kernel);
	enter_private_net();
	bring_lo_up();
	ifindex = (int)if_nametoindex("lo");
	if (ifindex == 0)
		fail("lo has no index");
	tx_before = lo_tx_packets();

	fd = netlink_open();
	begin(&req, RTM_NEWQDISC,
	      NLM_F_REQUEST | NLM_F_ACK | NLM_F_CREATE | NLM_F_EXCL,
	      ifindex, 1);
	add_netem(&req, NS_20MS);
	exchange(fd, &req, 0, ifindex, &setup_errno, &setup_ns);
	if (setup_errno != 0) {
		printf("FAIL create netem returned %d\n", setup_errno);
		return 1;
	}

	begin(&req, RTM_GETQDISC, NLM_F_REQUEST | NLM_F_DUMP, ifindex, 0);
	exchange(fd, &req, 1, ifindex, &setup_errno, &setup_ns);
	if (setup_ns != NS_20MS) {
		printf("FAIL setup delay is %lld ns\n", setup_ns);
		return 1;
	}

	begin(&req, RTM_NEWQDISC, NLM_F_REQUEST | NLM_F_ACK, ifindex, 1);
	add_netem(&req, NS_100MS);
	add_empty_stab(&req);
	exchange(fd, &req, 0, ifindex, &change_errno, &dump_ns);

	begin(&req, RTM_GETQDISC, NLM_F_REQUEST | NLM_F_DUMP, ifindex, 0);
	exchange(fd, &req, 1, ifindex, &setup_errno, &dump_ns);
	tx_after = lo_tx_packets();
	close(fd);

	printf("RESULT kernel=%s setup_ns=%lld change_errno=%d dump_ns=%lld tx_delta=%lld\n",
	       kernel, setup_ns, change_errno, dump_ns, tx_after - tx_before);
	printf("delay after rejected change: %lld ms\n", dump_ns / 1000000);

	if (change_errno != -EINVAL) {
		printf("FAIL change returned %d, want %d\n", change_errno, -EINVAL);
		bad = 1;
	}
	if (dump_ns != want) {
		printf("FAIL dump is %lld ns, want %lld ns\n", dump_ns, want);
		bad = 1;
	}
	if (tx_after != tx_before) {
		printf("FAIL lo transmitted %lld packets\n", tx_after - tx_before);
		bad = 1;
	}
	if (!bad)
		printf("ok qdisc-stab\n");
	return bad ? 1 : 0;
}
