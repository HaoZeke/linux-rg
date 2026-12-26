/* SPDX-License-Identifier: GPL-2.0 */
/* Load rg_slice_fq and attach it as the root qdisc of one interface.
 * The struct_ops link is pinned so this process can exit. bpffs is not
 * visible inside a new mount namespace, so a --netns path switches only
 * the network namespace after the pin.
 */
#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <linux/netlink.h>
#include <linux/pkt_sched.h>
#include <linux/rtnetlink.h>
#include <net/if.h>
#include <sys/socket.h>

#include <bpf/bpf.h>
#include <bpf/libbpf.h>

#include "classify.h"
#include "rg_slice_fq.skel.h"

static int libbpf_pr(enum libbpf_print_level level, const char *fmt, va_list ap)
{
	(void)level;
	return vfprintf(stderr, fmt, ap);
}

static void die(const char *what)
{
	fprintf(stderr, "linux-rg-slice-fq: %s: %s\n", what, strerror(errno));
	exit(1);
}

static unsigned long long num(const char *s, const char *what)
{
	char *end = NULL;
	unsigned long long v;

	errno = 0;
	v = strtoull(s, &end, 0);
	if (errno || !end || *end)
		die(what);
	return v;
}

static void enter_netns(const char *path)
{
	int fd;

	if (!path)
		return;
	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		die(path);
	if (setns(fd, CLONE_NEWNET) < 0)
		die("setns");
	close(fd);
}

static void nla_put(struct nlmsghdr *n, size_t cap, int type, const void *data, int len)
{
	struct nlattr *a;
	int aligned;

	aligned = NLA_ALIGN(NLA_HDRLEN + len);
	if (NLMSG_ALIGN(n->nlmsg_len) + aligned > cap)
		die("netlink message");
	a = (struct nlattr *)((char *)n + NLMSG_ALIGN(n->nlmsg_len));
	a->nla_type = type;
	a->nla_len = NLA_HDRLEN + len;
	memcpy((char *)a + NLA_HDRLEN, data, (size_t)len);
	n->nlmsg_len = NLMSG_ALIGN(n->nlmsg_len) + aligned;
}

static void qdisc_request(int ifindex, int type, const char *kind)
{
	struct {
		struct nlmsghdr n;
		struct tcmsg t;
		char buf[64];
	} req;
	struct sockaddr_nl addr;
	char resp[512];
	struct nlmsghdr *h;
	struct nlmsgerr *err;
	int fd, n;

	memset(&req, 0, sizeof(req));
	req.n.nlmsg_len = NLMSG_LENGTH(sizeof(req.t));
	req.n.nlmsg_type = type;
	req.n.nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK;
	if (type == RTM_NEWQDISC)
		req.n.nlmsg_flags |= NLM_F_CREATE | NLM_F_REPLACE;
	req.t.tcm_family = AF_UNSPEC;
	req.t.tcm_ifindex = ifindex;
	req.t.tcm_parent = TC_H_ROOT;
	req.t.tcm_handle = TC_H_MAKE(1 << 16, 0);
	nla_put(&req.n, sizeof(req), TCA_KIND, kind, (int)strlen(kind) + 1);

	fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_ROUTE);
	if (fd < 0)
		die("netlink socket");
	memset(&addr, 0, sizeof(addr));
	addr.nl_family = AF_NETLINK;
	if (sendto(fd, &req, req.n.nlmsg_len, 0, (struct sockaddr *)&addr, sizeof(addr)) < 0)
		die("netlink send");
	n = (int)recv(fd, resp, sizeof(resp), 0);
	if (n < 0)
		die("netlink recv");
	h = (struct nlmsghdr *)resp;
	if (!NLMSG_OK(h, (unsigned int)n) || h->nlmsg_type != NLMSG_ERROR)
		die("netlink reply");
	err = (struct nlmsgerr *)NLMSG_DATA(h);
	if (err->error) {
		errno = -err->error;
		die(type == RTM_NEWQDISC ? "add qdisc" : "delete qdisc");
	}
	close(fd);
}

static void usage(void)
{
	fprintf(stderr,
		"usage: linux-rg-slice-fq add IFACE [--seat-cgid N] [--agent-cgid N]\n"
		"           [--seat-mark N] [--agent-mark N] [--rate-bps N] [--burst N]\n"
		"           [--netns PATH] [--pin PATH]\n"
		"       linux-rg-slice-fq del IFACE [--netns PATH] [--pin PATH]\n");
	exit(2);
}

int main(int argc, char **argv)
{
	const char *cmd, *iface, *netns = NULL, *pin = "/sys/fs/bpf/rg_slice_fq";
	unsigned long long seat_cgid = 0, agent_cgid = 0, rate = 0, burst = 65536;
	unsigned long long seat_mark = RG_MARK_SEAT, agent_mark = RG_MARK_AGENT;
	struct rg_slice_fq *skel = NULL;
	int ifindex, i, err;

	if (argc < 3)
		usage();
	cmd = argv[1];
	iface = argv[2];
	for (i = 3; i < argc; i++) {
		const char *key = argv[i];
		const char *val;

		if (i + 1 >= argc)
			usage();
		val = argv[++i];
		if (!strcmp(key, "--seat-cgid"))
			seat_cgid = num(val, key);
		else if (!strcmp(key, "--agent-cgid"))
			agent_cgid = num(val, key);
		else if (!strcmp(key, "--seat-mark"))
			seat_mark = num(val, key);
		else if (!strcmp(key, "--agent-mark"))
			agent_mark = num(val, key);
		else if (!strcmp(key, "--rate-bps"))
			rate = num(val, key);
		else if (!strcmp(key, "--burst"))
			burst = num(val, key);
		else if (!strcmp(key, "--netns"))
			netns = val;
		else if (!strcmp(key, "--pin"))
			pin = val;
		else
			usage();
	}

	libbpf_set_print(libbpf_pr);
	if (!strcmp(cmd, "del")) {
		enter_netns(netns);
		ifindex = (int)if_nametoindex(iface);
		if (!ifindex)
			die(iface);
		qdisc_request(ifindex, RTM_DELQDISC, "rg_slice_fq");
		if (unlink(pin) < 0 && errno != ENOENT)
			die(pin);
		printf("rg_slice_fq: deleted %s\n", iface);
		return 0;
	}
	if (strcmp(cmd, "add"))
		usage();

	skel = rg_slice_fq__open();
	if (!skel) {
		fprintf(stderr, "linux-rg-slice-fq: open failed\n");
		return 1;
	}
	if (!skel->rodata) {
		fprintf(stderr, "linux-rg-slice-fq: no rodata\n");
		return 1;
	}
	skel->rodata->rg_seat_cgid = seat_cgid;
	skel->rodata->rg_agent_cgid = agent_cgid;
	skel->rodata->rg_seat_mark = (unsigned int)seat_mark;
	skel->rodata->rg_agent_mark = (unsigned int)agent_mark;
	skel->rodata->rg_rate_bps = rate;
	skel->rodata->rg_burst = burst;
	err = rg_slice_fq__load(skel);
	if (err) {
		fprintf(stderr, "linux-rg-slice-fq: load failed: %s\n", strerror(-err));
		return 1;
	}
	err = rg_slice_fq__attach(skel);
	if (err) {
		fprintf(stderr, "linux-rg-slice-fq: attach failed: %s\n", strerror(-err));
		return 1;
	}
	if (unlink(pin) < 0 && errno != ENOENT)
		die(pin);
	err = bpf_link__pin(skel->links.rg_slice_fq, pin);
	if (err) {
		fprintf(stderr, "linux-rg-slice-fq: pin %s failed: %s\n", pin, strerror(-err));
		return 1;
	}
	enter_netns(netns);
	ifindex = (int)if_nametoindex(iface);
	if (!ifindex)
		die(iface);
	qdisc_request(ifindex, RTM_NEWQDISC, "rg_slice_fq");
	rg_slice_fq__destroy(skel);
	printf("rg_slice_fq: added %s\n", iface);
	return 0;
}
