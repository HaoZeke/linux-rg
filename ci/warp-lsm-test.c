// SPDX-License-Identifier: 0BSD
/*
 * Self-contained KVM boot test for Phase 1 Warp LSM and underlay TX allowlist.
 *
 * Usage:
 *   warp-lsm-test <warp_ns> <isp_ns> <phy_dev> <isp_dev> <tun_dev>
 *   warp-lsm-test --baseline <warp_ns> <isp_ns> <phy_dev> <isp_dev>
 *   warp-lsm-test --sealed-exec <init_net_fd> <init_sock_fd> <outside_pid> <phy_dev> <tun_dev>
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/bpf.h>
#include <linux/genetlink.h>
#include <linux/icmp.h>
#include <linux/icmpv6.h>
#include <linux/if_arp.h>
#include <linux/if_ether.h>
#include <linux/if_packet.h>
#include <linux/ip.h>
#include <linux/ipv6.h>
#include <linux/netlink.h>
#include <linux/prctl.h>
#include <linux/rtnetlink.h>
#include <linux/securebits.h>
#include <linux/tcp.h>
#include <linux/udp.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/ptrace.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#define WARP_SEAL_PATH     "/sys/kernel/security/warp/seal"
#define WARP_UNDERLAY_PATH "/sys/kernel/security/warp/underlay"
#define LSM_LIST_PATH      "/sys/kernel/security/lsm"

#define UNDERLAY_LOCAL_IP4  "198.51.100.1"
#define UNDERLAY_PEER_IP4   "198.51.100.2"
#define UNDERLAY_WRONG_IP4  "198.51.100.99"
#define UNDERLAY_LOCAL_IP6  "fd00:51::1"
#define UNDERLAY_PEER_IP6   "fd00:51::2"
#define UNDERLAY_WG_PORT    51820
#define UNDERLAY_BAD_PORT   9999

#define TUN_PEER_IP4        "10.77.0.1"
#define TUN_LOCAL_IP4       "10.77.0.2"
#define TUN_TEST_PORT       4242

struct cap_user_header {
	uint32_t version;
	int pid;
};

struct cap_user_data {
	uint32_t effective;
	uint32_t permitted;
	uint32_t inheritable;
};

static void die(const char *fmt, ...)
{
	va_list ap;

	fprintf(stderr, "reason: ");
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputc('\n', stderr);
	exit(1);
}

static int read_file_str(const char *path, char *buf, size_t len)
{
	int fd = open(path, O_RDONLY);
	ssize_t n;

	if (fd < 0)
		return -errno;
	n = read(fd, buf, len - 1);
	close(fd);
	if (n < 0)
		return -errno;
	buf[n] = '\0';
	return (int)n;
}

static int write_file_str(const char *path, const char *s)
{
	int fd = open(path, O_WRONLY);
	ssize_t n;
	size_t len = strlen(s);

	if (fd < 0)
		return -errno;
	n = write(fd, s, len);
	if (n < 0) {
		int err = errno;

		close(fd);
		return -err;
	}
	close(fd);
	return (size_t)n == len ? 0 : -EIO;
}

static long long read_underlay_counter(const char *key)
{
	char buf[4096];
	char *p, *end;
	size_t klen = strlen(key);

	if (read_file_str(WARP_UNDERLAY_PATH, buf, sizeof(buf)) < 0)
		die("cannot read %s: %s", WARP_UNDERLAY_PATH, strerror(errno));
	p = buf;
	while (*p) {
		if (strncmp(p, key, klen) == 0 && p[klen] == ':') {
			long long val = strtoll(p + klen + 1, &end, 10);

			if (end != p + klen + 1)
				return val;
		}
		p = strchr(p, '\n');
		if (!p)
			break;
		p++;
	}
	die("counter %s missing from %s", key, WARP_UNDERLAY_PATH);
	return -1;
}

static long long read_netdev_tx_dropped(const char *ifname)
{
	char path[128], buf[64];

	snprintf(path, sizeof(path), "/sys/class/net/%s/statistics/tx_dropped",
		 ifname);
	if (read_file_str(path, buf, sizeof(buf)) < 0)
		die("cannot read %s", path);
	return strtoll(buf, NULL, 10);
}

static int open_ns(const char *path)
{
	int fd = open(path, O_RDONLY);

	if (fd < 0)
		die("open(%s): %s", path, strerror(errno));
	return fd;
}

static int get_ifindex_and_mac(const char *ifname, uint8_t mac[6])
{
	struct ifreq ifr;
	int fd = socket(AF_INET, SOCK_DGRAM, 0);

	if (fd < 0)
		die("socket(AF_INET): %s", strerror(errno));
	memset(&ifr, 0, sizeof(ifr));
	snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "%s", ifname);
	if (ioctl(fd, SIOCGIFINDEX, &ifr) < 0)
		die("SIOCGIFINDEX(%s): %s", ifname, strerror(errno));
	int idx = ifr.ifr_ifindex;

	if (mac) {
		if (ioctl(fd, SIOCGIFHWADDR, &ifr) < 0)
			die("SIOCGIFHWADDR(%s): %s", ifname, strerror(errno));
		memcpy(mac, ifr.ifr_hwaddr.sa_data, 6);
	}
	close(fd);
	return idx;
}

static uint16_t ip_checksum(const void *data, size_t len)
{
	const uint16_t *p = data;
	uint32_t sum = 0;

	while (len > 1) {
		sum += *p++;
		len -= 2;
	}
	if (len == 1)
		sum += *(const uint8_t *)p;
	while (sum >> 16)
		sum = (sum & 0xffff) + (sum >> 16);
	return (uint16_t)~sum;
}

static int open_sniffer_in_ns(int isp_ns_fd, int init_ns_fd,
			      const char *isp_dev, uint8_t isp_mac[6])
{
	struct sockaddr_ll sll;
	int idx, s;

	if (setns(isp_ns_fd, CLONE_NEWNET) < 0)
		die("setns(isp): %s", strerror(errno));

	idx = get_ifindex_and_mac(isp_dev, isp_mac);
	s = socket(AF_PACKET, SOCK_RAW, htons(ETH_P_ALL));
	if (s < 0)
		die("sniffer socket(AF_PACKET): %s", strerror(errno));

	memset(&sll, 0, sizeof(sll));
	sll.sll_family = AF_PACKET;
	sll.sll_protocol = htons(ETH_P_ALL);
	sll.sll_ifindex = idx;
	if (bind(s, (struct sockaddr *)&sll, sizeof(sll)) < 0)
		die("sniffer bind(%s): %s", isp_dev, strerror(errno));

	if (setns(init_ns_fd, CLONE_NEWNET) < 0)
		die("setns(init): %s", strerror(errno));

	return s;
}

static void drain_sniffer(int s)
{
	uint8_t buf[2048];
	struct pollfd pfd = { .fd = s, .events = POLLIN };

	while (poll(&pfd, 1, 10) > 0) {
		if (recv(s, buf, sizeof(buf), MSG_DONTWAIT) <= 0)
			break;
	}
}

static bool sniffer_wait_tag(int s, uint16_t want_ethertype,
			     const uint8_t *tag, size_t tag_len, int timeout_ms)
{
	uint8_t buf[2048];
	int elapsed = 0;

	while (elapsed < timeout_ms) {
		struct pollfd pfd = { .fd = s, .events = POLLIN };
		int step = timeout_ms - elapsed;
		ssize_t n;

		if (step > 50)
			step = 50;
		int r = poll(&pfd, 1, step);

		if (r < 0) {
			if (errno == EINTR)
				continue;
			die("sniffer poll: %s", strerror(errno));
		}
		if (r == 0) {
			elapsed += step;
			continue;
		}
		n = recv(s, buf, sizeof(buf), MSG_DONTWAIT);
		if (n < (ssize_t)sizeof(struct ethhdr))
			continue;
		const struct ethhdr *eth = (const struct ethhdr *)buf;

		if (ntohs(eth->h_proto) != want_ethertype)
			continue;
		if (!tag || tag_len == 0)
			return true;
		if (memmem(buf, (size_t)n, tag, tag_len) != NULL)
			return true;
	}
	return false;
}

static void send_raw_l2(int ifindex, const void *frame, size_t len,
			bool qdisc_bypass)
{
	struct sockaddr_ll sll;
	int s = socket(AF_PACKET, SOCK_RAW, htons(ETH_P_ALL));

	if (s < 0)
		die("raw tx socket(AF_PACKET): %s", strerror(errno));

	memset(&sll, 0, sizeof(sll));
	sll.sll_family = AF_PACKET;
	sll.sll_ifindex = ifindex;
	if (bind(s, (struct sockaddr *)&sll, sizeof(sll)) < 0)
		die("raw tx bind: %s", strerror(errno));

	if (qdisc_bypass) {
		int one = 1;

		if (setsockopt(s, SOL_PACKET, PACKET_QDISC_BYPASS,
			       &one, sizeof(one)) < 0)
			die("PACKET_QDISC_BYPASS: %s", strerror(errno));
	}

	if (send(s, frame, len, 0) != (ssize_t)len)
		die("raw tx send: %s", strerror(errno));
	close(s);
}

static size_t build_ipv4_udp_frame(uint8_t *out, const uint8_t src_mac[6],
				   const uint8_t dst_mac[6],
				   const char *src_ip, const char *dst_ip,
				   uint16_t sport, uint16_t dport,
				   const char *payload)
{
	struct ethhdr *eth = (struct ethhdr *)out;
	struct iphdr *iph = (struct iphdr *)(out + sizeof(*eth));
	struct udphdr *uh = (struct udphdr *)(iph + 1);
	size_t plen = strlen(payload);
	uint8_t *data = (uint8_t *)(uh + 1);

	memcpy(eth->h_dest, dst_mac, 6);
	memcpy(eth->h_source, src_mac, 6);
	eth->h_proto = htons(ETH_P_IP);

	memset(iph, 0, sizeof(*iph));
	iph->version = 4;
	iph->ihl = 5;
	iph->ttl = 64;
	iph->protocol = IPPROTO_UDP;
	iph->tot_len = htons((uint16_t)(sizeof(*iph) + sizeof(*uh) + plen));
	inet_pton(AF_INET, src_ip, &iph->saddr);
	inet_pton(AF_INET, dst_ip, &iph->daddr);
	iph->check = ip_checksum(iph, sizeof(*iph));

	uh->source = htons(sport);
	uh->dest = htons(dport);
	uh->len = htons((uint16_t)(sizeof(*uh) + plen));
	uh->check = 0;

	memcpy(data, payload, plen);
	return sizeof(*eth) + sizeof(*iph) + sizeof(*uh) + plen;
}

static size_t build_ipv4_tcp_frame(uint8_t *out, const uint8_t src_mac[6],
				   const uint8_t dst_mac[6],
				   const char *src_ip, const char *dst_ip,
				   uint16_t sport, uint16_t dport,
				   const char *payload)
{
	struct ethhdr *eth = (struct ethhdr *)out;
	struct iphdr *iph = (struct iphdr *)(out + sizeof(*eth));
	struct tcphdr *th = (struct tcphdr *)(iph + 1);
	size_t plen = strlen(payload);
	uint8_t *data = (uint8_t *)(th + 1);

	memcpy(eth->h_dest, dst_mac, 6);
	memcpy(eth->h_source, src_mac, 6);
	eth->h_proto = htons(ETH_P_IP);

	memset(iph, 0, sizeof(*iph));
	iph->version = 4;
	iph->ihl = 5;
	iph->ttl = 64;
	iph->protocol = IPPROTO_TCP;
	iph->tot_len = htons((uint16_t)(sizeof(*iph) + sizeof(*th) + plen));
	inet_pton(AF_INET, src_ip, &iph->saddr);
	inet_pton(AF_INET, dst_ip, &iph->daddr);
	iph->check = ip_checksum(iph, sizeof(*iph));

	memset(th, 0, sizeof(*th));
	th->source = htons(sport);
	th->dest = htons(dport);
	th->doff = 5;
	th->syn = 1;
	th->window = htons(65535);

	memcpy(data, payload, plen);
	return sizeof(*eth) + sizeof(*iph) + sizeof(*th) + plen;
}

static size_t build_ipv4_icmp_frame(uint8_t *out, const uint8_t src_mac[6],
				    const uint8_t dst_mac[6],
				    const char *src_ip, const char *dst_ip,
				    const char *payload)
{
	struct ethhdr *eth = (struct ethhdr *)out;
	struct iphdr *iph = (struct iphdr *)(out + sizeof(*eth));
	struct icmphdr *ic = (struct icmphdr *)(iph + 1);
	size_t plen = strlen(payload);
	uint8_t *data = (uint8_t *)(ic + 1);

	memcpy(eth->h_dest, dst_mac, 6);
	memcpy(eth->h_source, src_mac, 6);
	eth->h_proto = htons(ETH_P_IP);

	memset(iph, 0, sizeof(*iph));
	iph->version = 4;
	iph->ihl = 5;
	iph->ttl = 64;
	iph->protocol = IPPROTO_ICMP;
	iph->tot_len = htons((uint16_t)(sizeof(*iph) + sizeof(*ic) + plen));
	inet_pton(AF_INET, src_ip, &iph->saddr);
	inet_pton(AF_INET, dst_ip, &iph->daddr);
	iph->check = ip_checksum(iph, sizeof(*iph));

	memset(ic, 0, sizeof(*ic));
	ic->type = ICMP_ECHO;
	memcpy(data, payload, plen);
	ic->checksum = ip_checksum(ic, sizeof(*ic) + plen);

	return sizeof(*eth) + sizeof(*iph) + sizeof(*ic) + plen;
}

static size_t build_ipv6_udp_frame(uint8_t *out, const uint8_t src_mac[6],
				   const uint8_t dst_mac[6],
				   const char *src_ip, const char *dst_ip,
				   uint16_t sport, uint16_t dport,
				   const char *payload)
{
	struct ethhdr *eth = (struct ethhdr *)out;
	struct ipv6hdr *ip6h = (struct ipv6hdr *)(out + sizeof(*eth));
	struct udphdr *uh = (struct udphdr *)(ip6h + 1);
	size_t plen = strlen(payload);
	uint8_t *data = (uint8_t *)(uh + 1);

	memcpy(eth->h_dest, dst_mac, 6);
	memcpy(eth->h_source, src_mac, 6);
	eth->h_proto = htons(ETH_P_IPV6);

	memset(ip6h, 0, sizeof(*ip6h));
	ip6h->version = 6;
	ip6h->payload_len = htons((uint16_t)(sizeof(*uh) + plen));
	ip6h->nexthdr = IPPROTO_UDP;
	ip6h->hop_limit = 64;
	inet_pton(AF_INET6, src_ip, &ip6h->saddr);
	inet_pton(AF_INET6, dst_ip, &ip6h->daddr);

	uh->source = htons(sport);
	uh->dest = htons(dport);
	uh->len = htons((uint16_t)(sizeof(*uh) + plen));
	uh->check = 0;

	memcpy(data, payload, plen);
	return sizeof(*eth) + sizeof(*ip6h) + sizeof(*uh) + plen;
}

static size_t build_ipv6_icmp_frame(uint8_t *out, const uint8_t src_mac[6],
				    const uint8_t dst_mac[6],
				    const char *src_ip, const char *dst_ip,
				    uint8_t icmp6_type, const char *payload)
{
	struct ethhdr *eth = (struct ethhdr *)out;
	struct ipv6hdr *ip6h = (struct ipv6hdr *)(out + sizeof(*eth));
	struct icmp6hdr *ic6 = (struct icmp6hdr *)(ip6h + 1);
	size_t plen = strlen(payload);
	uint8_t *data = (uint8_t *)(ic6 + 1);

	memcpy(eth->h_dest, dst_mac, 6);
	memcpy(eth->h_source, src_mac, 6);
	eth->h_proto = htons(ETH_P_IPV6);

	memset(ip6h, 0, sizeof(*ip6h));
	ip6h->version = 6;
	ip6h->payload_len = htons((uint16_t)(sizeof(*ic6) + plen));
	ip6h->nexthdr = IPPROTO_ICMPV6;
	ip6h->hop_limit = 255;
	inet_pton(AF_INET6, src_ip, &ip6h->saddr);
	inet_pton(AF_INET6, dst_ip, &ip6h->daddr);

	memset(ic6, 0, sizeof(*ic6));
	ic6->icmp6_type = icmp6_type;
	memcpy(data, payload, plen);

	return sizeof(*eth) + sizeof(*ip6h) + sizeof(*ic6) + plen;
}

static size_t build_simple_l2_frame(uint8_t *out, const uint8_t src_mac[6],
				    const uint8_t dst_mac[6],
				    uint16_t ethertype, const char *payload)
{
	struct ethhdr *eth = (struct ethhdr *)out;
	size_t plen = strlen(payload);

	memcpy(eth->h_dest, dst_mac, 6);
	memcpy(eth->h_source, src_mac, 6);
	eth->h_proto = htons(ethertype);
	memcpy(out + sizeof(*eth), payload, plen);
	return sizeof(*eth) + plen;
}

static void send_inet_udp4(const char *dst_ip, uint16_t dport,
			   const char *payload)
{
	struct sockaddr_in dst;
	int s = socket(AF_INET, SOCK_DGRAM, 0);

	if (s < 0)
		die("socket(AF_INET, SOCK_DGRAM): %s", strerror(errno));
	memset(&dst, 0, sizeof(dst));
	dst.sin_family = AF_INET;
	dst.sin_port = htons(dport);
	if (inet_pton(AF_INET, dst_ip, &dst.sin_addr) != 1)
		die("inet_pton(%s)", dst_ip);
	if (sendto(s, payload, strlen(payload), 0,
		   (struct sockaddr *)&dst, sizeof(dst)) < 0)
		die("sendto(%s:%u): %s", dst_ip, dport, strerror(errno));
	close(s);
}

static int try_bpf_map_create(void)
{
	union bpf_attr attr;

	memset(&attr, 0, sizeof(attr));
	attr.map_type = BPF_MAP_TYPE_ARRAY;
	attr.key_size = 4;
	attr.value_size = 4;
	attr.max_entries = 1;
	return (int)syscall(SYS_bpf, BPF_MAP_CREATE, &attr, sizeof(attr));
}

static void expect_denied(const char *label, long ret, int err)
{
	if (ret >= 0)
		die("%s unexpectedly succeeded (ret=%ld)", label, ret);
	if (err != EPERM && err != EACCES)
		die("%s failed with unexpected errno %d (%s)",
		    label, err, strerror(err));
}

#define EXPECT_DENIED(label, expr) do { \
	errno = 0; \
	long _warp_rc = (long)(expr); \
	int _warp_err = errno; \
	expect_denied((label), _warp_rc, _warp_err); \
} while (0)

static void expect_open_denied(const char *path)
{
	int fd = open(path, O_RDONLY);
	int err = errno;

	if (fd >= 0) {
		close(fd);
		die("open(%s) unexpectedly succeeded while sealed", path);
	}
	if (err != EPERM && err != EACCES)
		die("open(%s) failed with %d (%s) instead of EPERM/EACCES",
		    path, err, strerror(err));
}

static void expect_open_allowed(const char *path)
{
	int fd = open(path, O_RDONLY);

	if (fd < 0)
		die("open(%s) unexpectedly failed: %s", path, strerror(errno));
	close(fd);
}

static int send_rtnl_msg(int fd, uint16_t type, uint16_t flags)
{
	struct {
		struct nlmsghdr nlh;
		struct ifinfomsg ifi;
	} req;
	struct sockaddr_nl dst;

	memset(&req, 0, sizeof(req));
	req.nlh.nlmsg_len = sizeof(req);
	req.nlh.nlmsg_type = type;
	req.nlh.nlmsg_flags = flags;
	req.nlh.nlmsg_seq = 1;
	req.ifi.ifi_family = AF_UNSPEC;

	memset(&dst, 0, sizeof(dst));
	dst.nl_family = AF_NETLINK;
	return (int)sendto(fd, &req, sizeof(req), 0,
			   (struct sockaddr *)&dst, sizeof(dst));
}

static int send_genl_nl80211_lookup(int fd)
{
	struct {
		struct nlmsghdr nlh;
		struct genlmsghdr gnlh;
		struct nlattr nla;
		char name[12];
	} req;
	struct sockaddr_nl dst;

	memset(&req, 0, sizeof(req));
	req.nlh.nlmsg_len = sizeof(req);
	req.nlh.nlmsg_type = GENL_ID_CTRL;
	req.nlh.nlmsg_flags = NLM_F_REQUEST;
	req.nlh.nlmsg_seq = 1;
	req.gnlh.cmd = CTRL_CMD_GETFAMILY;
	req.gnlh.version = 1;
	req.nla.nla_len = NLA_HDRLEN + 8;
	req.nla.nla_type = CTRL_ATTR_FAMILY_NAME;
	memcpy(req.name, "nl80211", 8);

	memset(&dst, 0, sizeof(dst));
	dst.nl_family = AF_NETLINK;
	return (int)sendto(fd, &req, sizeof(req), 0,
			   (struct sockaddr *)&dst, sizeof(dst));
}

static pid_t start_sleeper(void)
{
	pid_t p = fork();

	if (p < 0)
		die("fork sleeper: %s", strerror(errno));
	if (p == 0) {
		for (;;)
			pause();
	}
	return p;
}

static void stop_child(pid_t p)
{
	if (p > 0) {
		kill(p, SIGKILL);
		waitpid(p, NULL, 0);
	}
}

static pid_t start_tunnel_echo_servers(int *ready_pipe_r)
{
	int pfd[2];
	pid_t pid;

	if (pipe(pfd) < 0)
		die("pipe: %s", strerror(errno));
	pid = fork();
	if (pid < 0)
		die("fork tunnel server: %s", strerror(errno));
	if (pid == 0) {
		struct sockaddr_in addr;
		int one = 1, udp_s, tcp_s;

		close(pfd[0]);
		udp_s = socket(AF_INET, SOCK_DGRAM, 0);
		tcp_s = socket(AF_INET, SOCK_STREAM, 0);
		if (udp_s < 0 || tcp_s < 0)
			_exit(2);
		setsockopt(tcp_s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
		memset(&addr, 0, sizeof(addr));
		addr.sin_family = AF_INET;
		addr.sin_port = htons(TUN_TEST_PORT);
		inet_pton(AF_INET, TUN_PEER_IP4, &addr.sin_addr);
		if (bind(udp_s, (struct sockaddr *)&addr, sizeof(addr)) < 0 ||
		    bind(tcp_s, (struct sockaddr *)&addr, sizeof(addr)) < 0 ||
		    listen(tcp_s, 4) < 0)
			_exit(3);
		if (write(pfd[1], "R", 1) != 1)
			_exit(4);
		close(pfd[1]);

		for (;;) {
			struct pollfd fds[2] = {
				{ .fd = udp_s, .events = POLLIN },
				{ .fd = tcp_s, .events = POLLIN },
			};
			if (poll(fds, 2, -1) <= 0)
				continue;
			if (fds[0].revents & POLLIN) {
				char buf[256];
				struct sockaddr_in peer;
				socklen_t plen = sizeof(peer);
				ssize_t n = recvfrom(udp_s, buf, sizeof(buf), 0,
						     (struct sockaddr *)&peer,
						     &plen);
				if (n > 0)
					(void)sendto(udp_s, buf, (size_t)n, 0,
						     (struct sockaddr *)&peer,
						     plen);
			}
			if (fds[1].revents & POLLIN) {
				int c = accept(tcp_s, NULL, NULL);
				if (c >= 0) {
					char buf[256];
					ssize_t n = read(c, buf, sizeof(buf));
					if (n > 0) {
						ssize_t w = write(c, buf, (size_t)n);
						(void)w;
					}
					close(c);
				}
			}
		}
	}
	close(pfd[1]);
	*ready_pipe_r = pfd[0];
	return pid;
}

static void run_tunnel_traffic_checks(void)
{
	struct sockaddr_in dst, lo_addr;
	char buf[64];
	const char *msg_lo = "warp-loopback-ok";
	const char *msg_udp = "warp-tunnel-udp-ok";
	const char *msg_tcp = "warp-tunnel-tcp-ok";
	ssize_t n;
	int s1, s2, s;
	struct timeval tv = { .tv_sec = 2, .tv_usec = 0 };

	/* 1. Loopback UDP inside warp netns */
	s1 = socket(AF_INET, SOCK_DGRAM, 0);
	s2 = socket(AF_INET, SOCK_DGRAM, 0);
	if (s1 < 0 || s2 < 0)
		die("loopback socket: %s", strerror(errno));
	setsockopt(s1, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	memset(&lo_addr, 0, sizeof(lo_addr));
	lo_addr.sin_family = AF_INET;
	lo_addr.sin_port = htons(4243);
	inet_pton(AF_INET, "127.0.0.1", &lo_addr.sin_addr);
	if (bind(s1, (struct sockaddr *)&lo_addr, sizeof(lo_addr)) < 0)
		die("loopback bind: %s", strerror(errno));
	if (sendto(s2, msg_lo, strlen(msg_lo), 0,
		   (struct sockaddr *)&lo_addr, sizeof(lo_addr)) < 0)
		die("loopback sendto: %s", strerror(errno));
	n = recv(s1, buf, sizeof(buf) - 1, 0);
	if (n != (ssize_t)strlen(msg_lo) || memcmp(buf, msg_lo, (size_t)n) != 0)
		die("loopback recv mismatch (n=%zd)", n);
	close(s1);
	close(s2);

	/* 2. Tunnel UDP across warp_tun0 -> warp_tun_u */
	s = socket(AF_INET, SOCK_DGRAM, 0);
	if (s < 0)
		die("tunnel udp socket: %s", strerror(errno));
	setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	memset(&dst, 0, sizeof(dst));
	dst.sin_family = AF_INET;
	dst.sin_port = htons(TUN_TEST_PORT);
	inet_pton(AF_INET, TUN_PEER_IP4, &dst.sin_addr);
	if (sendto(s, msg_udp, strlen(msg_udp), 0,
		   (struct sockaddr *)&dst, sizeof(dst)) < 0)
		die("tunnel udp sendto: %s", strerror(errno));
	n = recv(s, buf, sizeof(buf) - 1, 0);
	if (n != (ssize_t)strlen(msg_udp) || memcmp(buf, msg_udp, (size_t)n) != 0)
		die("tunnel udp recv mismatch (n=%zd)", n);
	close(s);

	/* 3. Tunnel TCP across warp_tun0 -> warp_tun_u */
	s = socket(AF_INET, SOCK_STREAM, 0);
	if (s < 0)
		die("tunnel tcp socket: %s", strerror(errno));
	setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	if (connect(s, (struct sockaddr *)&dst, sizeof(dst)) < 0)
		die("tunnel tcp connect: %s", strerror(errno));
	if (write(s, msg_tcp, strlen(msg_tcp)) != (ssize_t)strlen(msg_tcp))
		die("tunnel tcp write: %s", strerror(errno));
	n = read(s, buf, sizeof(buf) - 1);
	if (n != (ssize_t)strlen(msg_tcp) || memcmp(buf, msg_tcp, (size_t)n) != 0)
		die("tunnel tcp read mismatch (n=%zd)", n);
	close(s);

	printf("ok warp allowed-traffic loopback=pass tunnel_udp=pass tunnel_tcp=pass\n");
}

static void run_unsealed_baseline(const char *warp_ns_path,
				  const char *isp_ns_path,
				  const char *phy_dev, const char *isp_dev,
				  bool expect_no_warp)
{
	int init_ns_fd = open_ns("/proc/self/ns/net");
	int warp_ns_fd = open_ns(warp_ns_path);
	int isp_ns_fd = open_ns(isp_ns_path);
	uint8_t phy_mac[6], isp_mac[6], frame[256];
	int phy_idx = get_ifindex_and_mac(phy_dev, phy_mac);
	int sniffer = open_sniffer_in_ns(isp_ns_fd, init_ns_fd, isp_dev, isp_mac);
	pid_t sleeper = start_sleeper();
	char sys_phy_path[128];
	int fd, s;
	size_t flen;

	if (expect_no_warp) {
		if (access(WARP_SEAL_PATH, F_OK) == 0)
			die("baseline expected no %s", WARP_SEAL_PATH);
		printf("ok warp baseline-unpatched warp_secfs=absent\n");
	}

	snprintf(sys_phy_path, sizeof(sys_phy_path),
		 "/sys/class/net/%s/address", phy_dev);

	/* Enter warp netns as unsealed uid 0 and verify escapes succeed. */
	if (setns(warp_ns_fd, CLONE_NEWNET) < 0)
		die("baseline setns(warp): %s", strerror(errno));

	if (geteuid() != 0)
		die("baseline must run as uid 0");

	if (setns(init_ns_fd, CLONE_NEWNET) < 0)
		die("unsealed setns(init_net) failed: %s", strerror(errno));
	if (setns(warp_ns_fd, CLONE_NEWNET) < 0)
		die("unsealed return setns(warp) failed: %s", strerror(errno));

	s = socket(AF_PACKET, SOCK_RAW, htons(ETH_P_ALL));
	if (s < 0)
		die("unsealed AF_PACKET failed: %s", strerror(errno));
	close(s);

	s = socket(AF_INET, SOCK_RAW, IPPROTO_ICMP);
	if (s < 0)
		die("unsealed SOCK_RAW failed: %s", strerror(errno));
	close(s);

	s = socket(AF_NETLINK, SOCK_RAW, NETLINK_NETFILTER);
	if (s < 0)
		die("unsealed NETLINK_NETFILTER failed: %s", strerror(errno));
	close(s);

	fd = try_bpf_map_create();
	if (fd < 0)
		die("unsealed bpf(BPF_MAP_CREATE) failed: %s", strerror(errno));
	close(fd);

	expect_open_allowed("/dev/mem");
	expect_open_allowed("/dev/vfio/vfio");
	expect_open_allowed("/dev/rfkill");
	expect_open_allowed("/dev/vhci");
	expect_open_allowed("/sys/kernel/debug");
	expect_open_allowed(sys_phy_path);
	expect_open_allowed("/proc/1/net/dev");

	if (ptrace(PTRACE_ATTACH, sleeper, NULL, NULL) < 0)
		die("unsealed ptrace failed: %s", strerror(errno));
	waitpid(sleeper, NULL, 0);
	if (ptrace(PTRACE_DETACH, sleeper, NULL, NULL) < 0)
		die("unsealed ptrace detach failed: %s", strerror(errno));

	if (setns(init_ns_fd, CLONE_NEWNET) < 0)
		die("restore init_net: %s", strerror(errno));

	/* Unmarked underlay NIC transmits non-allowlisted frames freely. */
	drain_sniffer(sniffer);
	send_inet_udp4(UNDERLAY_PEER_IP4, UNDERLAY_BAD_PORT, "UNMARKED-UDP-9999");
	if (!sniffer_wait_tag(sniffer, ETH_P_IP,
			      (const uint8_t *)"UNMARKED-UDP-9999", 17, 1500))
		die("unmarked NIC did not transmit non-allowlisted UDP");

	flen = build_simple_l2_frame(frame, phy_mac, isp_mac,
				     0x88B5, "UNMARKED-ETH-88B5");
	send_raw_l2(phy_idx, frame, flen, false);
	if (!sniffer_wait_tag(sniffer, 0x88B5,
			      (const uint8_t *)"UNMARKED-ETH-88B5", 17, 1500))
		die("unmarked NIC did not transmit custom ethertype 0x88B5");

	printf("ok warp unsealed-baseline escapes=allowed unmarked_tx=allowed\n");

	stop_child(sleeper);
	close(sniffer);
	close(init_ns_fd);
	close(warp_ns_fd);
	close(isp_ns_fd);
}

static int run_sealed_exec_mode(int argc, char **argv)
{
	int init_net_fd, init_sock_fd;
	pid_t outside_pid;
	const char *phy_dev, *tun_dev;
	char buf[128], sys_phy[128], sys_tun[128];
	struct sockaddr_in dst;
	int r;

	if (argc != 7)
		die("bad --sealed-exec args");
	init_net_fd = atoi(argv[2]);
	init_sock_fd = atoi(argv[3]);
	outside_pid = (pid_t)atoi(argv[4]);
	phy_dev = argv[5];
	tun_dev = argv[6];

	if (getuid() != 0 || geteuid() != 0)
		die("sealed-exec lost uid 0");
	if (read_file_str(WARP_SEAL_PATH, buf, sizeof(buf)) < 0 ||
	    strncmp(buf, "sealed id=", 10) != 0)
		die("sealed-exec lost seal state: %s", buf);

	EXPECT_DENIED("exec setns(init_net)",
		      setns(init_net_fd, CLONE_NEWNET));
	EXPECT_DENIED("exec AF_PACKET",
		      socket(AF_PACKET, SOCK_RAW, htons(ETH_P_ALL)));
	EXPECT_DENIED("exec SOCK_RAW",
		      socket(AF_INET, SOCK_RAW, IPPROTO_ICMP));
	EXPECT_DENIED("exec ptrace(outside)",
		      ptrace(PTRACE_ATTACH, outside_pid, NULL, NULL));
	expect_open_denied("/dev/mem");
	snprintf(sys_phy, sizeof(sys_phy), "/sys/class/net/%s/address", phy_dev);
	expect_open_denied(sys_phy);
	expect_open_allowed("/sys/class/net/lo/operstate");
	expect_open_allowed("/proc/self/net/dev");
	(void)tun_dev;
	(void)sys_tun;

	memset(&dst, 0, sizeof(dst));
	dst.sin_family = AF_INET;
	dst.sin_port = htons(UNDERLAY_BAD_PORT);
	inet_pton(AF_INET, UNDERLAY_PEER_IP4, &dst.sin_addr);
	r = (int)sendto(init_sock_fd, "escape", 6, 0,
			(struct sockaddr *)&dst, sizeof(dst));
	expect_denied("exec sendto(init_sock)", r, errno);

	printf("ok warp exec-inherited uid=0 sealed=yes\n");
	return 0;
}

static void run_sealed_plane_test(const char *self_exe,
				  const char *warp_ns_path,
				  const char *phy_dev, const char *tun_dev)
{
	int init_ns_fd = open_ns("/proc/self/ns/net");
	int warp_ns_fd = open_ns(warp_ns_path);
	int init_sock_fd = socket(AF_INET, SOCK_DGRAM, 0);
	int seal_wr_fd = open(WARP_SEAL_PATH, O_WRONLY);
	int underlay_wr_fd = open(WARP_UNDERLAY_PATH, O_WRONLY);
	int ready_r = -1;
	pid_t server_pid = start_tunnel_echo_servers(&ready_r);
	pid_t sleeper_pid = start_sleeper();
	char ready_ch = 0;
	pid_t child;
	int status = 0;

	if (init_sock_fd < 0 || seal_wr_fd < 0 || underlay_wr_fd < 0)
		die("pre-seal fd setup failed: %s", strerror(errno));
	if (read(ready_r, &ready_ch, 1) != 1 || ready_ch != 'R')
		die("tunnel echo server failed to start");
	close(ready_r);

	/* Sealing in init_net must be refused with EINVAL. */
	if (write_file_str(WARP_SEAL_PATH, "seal\n") != -EINVAL)
		die("seal in init_net was not rejected with EINVAL");

	child = fork();
	if (child < 0)
		die("fork sealed child: %s", strerror(errno));
	if (child == 0) {
		char buf[128], sys_phy[128], sys_tun[128];
		struct sockaddr_in dst;
		struct cap_user_header ch = { 0x20080522, 0 };
		struct cap_user_data cd[2];
		pid_t gc;
		int gc_status = 0, nl, r;
		char dummy_mod[16] = { 0 };

		if (setns(warp_ns_fd, CLONE_NEWNET) < 0)
			die("child setns(warp): %s", strerror(errno));

		/* Seal the child into the warp plane while keeping uid 0. */
		if (write(seal_wr_fd, "seal\n", 5) != 5)
			die("child seal write failed: %s", strerror(errno));

		if (getuid() != 0 || geteuid() != 0)
			die("sealed child is not uid 0");
		if (read_file_str(WARP_SEAL_PATH, buf, sizeof(buf)) < 0 ||
		    strncmp(buf, "sealed id=", 10) != 0)
			die("unexpected seal status: %s", buf);
		printf("ok warp sealed uid=0 status=%s", buf);

		/* Immutability and privilege-widening refusals */
		EXPECT_DENIED("re-seal pre-opened fd",
			      write(seal_wr_fd, "seal\n", 5));
		EXPECT_DENIED("underlay write pre-opened fd",
			      write(underlay_wr_fd, "clear_udp\n", 10));
		EXPECT_DENIED("open seal O_WRONLY",
			      open(WARP_SEAL_PATH, O_WRONLY));
		EXPECT_DENIED("open underlay O_RDONLY",
			      open(WARP_UNDERLAY_PATH, O_RDONLY));
		EXPECT_DENIED("prctl(PR_SET_SECUREBITS, 0)",
			      prctl(PR_SET_SECUREBITS, 0, 0, 0, 0));
		memset(cd, 0, sizeof(cd));
		cd[0].effective = 1U << 21; /* CAP_SYS_ADMIN */
		cd[0].permitted = 1U << 21;
		EXPECT_DENIED("capset(CAP_SYS_ADMIN)",
			      syscall(SYS_capset, &ch, cd));

		/* Underlay netns escape refusals */
		EXPECT_DENIED("setns(init_net)",
			      setns(init_ns_fd, CLONE_NEWNET));
		EXPECT_DENIED("unshare(CLONE_NEWNET)",
			      unshare(CLONE_NEWNET));
		EXPECT_DENIED("unshare(CLONE_NEWUSER)",
			      unshare(CLONE_NEWUSER));
		memset(&dst, 0, sizeof(dst));
		dst.sin_family = AF_INET;
		dst.sin_port = htons(UNDERLAY_BAD_PORT);
		inet_pton(AF_INET, UNDERLAY_PEER_IP4, &dst.sin_addr);
		r = (int)sendto(init_sock_fd, "leak", 4, 0,
				(struct sockaddr *)&dst, sizeof(dst));
		expect_denied("sendto(inherited init_net sock)", r, errno);
		printf("ok warp denied-netns-escape setns=EPERM unshare_net=EPERM unshare_user=EPERM init_sock=EPERM\n");

		/* Raw, packet, and underlay netlink socket refusals */
		EXPECT_DENIED("socket(AF_PACKET)",
			      socket(AF_PACKET, SOCK_RAW, htons(ETH_P_ALL)));
		EXPECT_DENIED("socket(AF_INET, SOCK_RAW)",
			      socket(AF_INET, SOCK_RAW, IPPROTO_ICMP));
		EXPECT_DENIED("socket(AF_INET6, SOCK_RAW)",
			      socket(AF_INET6, SOCK_RAW, IPPROTO_ICMPV6));
		EXPECT_DENIED("socket(NETLINK_NETFILTER)",
			      socket(AF_NETLINK, SOCK_RAW, NETLINK_NETFILTER));
		EXPECT_DENIED("socket(NETLINK_XFRM)",
			      socket(AF_NETLINK, SOCK_RAW, NETLINK_XFRM));

		nl = socket(AF_NETLINK, SOCK_RAW, NETLINK_ROUTE);
		if (nl < 0)
			die("sealed NETLINK_ROUTE create failed: %s",
			    strerror(errno));
		EXPECT_DENIED("rtnl RTM_NEWLINK",
			      send_rtnl_msg(nl, RTM_NEWLINK,
					    NLM_F_REQUEST | NLM_F_CREATE));
		if (send_rtnl_msg(nl, RTM_GETLINK,
				  NLM_F_REQUEST | NLM_F_DUMP) < 0)
			die("sealed rtnl RTM_GETLINK failed: %s",
			    strerror(errno));
		close(nl);

		nl = socket(AF_NETLINK, SOCK_RAW, NETLINK_GENERIC);
		if (nl < 0)
			die("sealed NETLINK_GENERIC create failed: %s",
			    strerror(errno));
		EXPECT_DENIED("genl nl80211 send",
			      send_genl_nl80211_lookup(nl));
		close(nl);
		printf("ok warp denied-sockets af_packet=EPERM raw=EPERM nl_nf=EPERM rtnl_newlink=EPERM genl_nl80211=EPERM rtnl_getlink=pass\n");

		/* BPF, module, kexec, ptrace, kill, mount refusals */
		EXPECT_DENIED("bpf(BPF_MAP_CREATE)",
			      try_bpf_map_create());
		EXPECT_DENIED("init_module",
			      syscall(SYS_init_module, dummy_mod,
				      sizeof(dummy_mod), ""));
		EXPECT_DENIED("kexec_load",
			      syscall(SYS_kexec_load, 0, 0, NULL, 0));
		EXPECT_DENIED("ptrace(outside_plane)",
			      ptrace(PTRACE_ATTACH, sleeper_pid, NULL, NULL));
		EXPECT_DENIED("kill(outside_plane)",
			      kill(sleeper_pid, 0));
		EXPECT_DENIED("mount(tmpfs)",
			      mount("tmpfs", "/tmp", "tmpfs", 0, NULL));
		printf("ok warp denied-priv bpf=EPERM module=EPERM kexec=EPERM ptrace=EPERM kill=EPERM mount=EPERM\n");

		/* Sensitive file_open refusals for uid 0 */
		snprintf(sys_phy, sizeof(sys_phy),
			 "/sys/class/net/%s/address", phy_dev);
		(void)sys_tun;
		expect_open_denied("/dev/mem");
		expect_open_denied("/dev/kmem");
		expect_open_denied("/dev/port");
		expect_open_denied("/dev/vfio/vfio");
		expect_open_denied("/dev/rfkill");
		expect_open_denied("/dev/vhci");
		expect_open_denied("/sys/kernel/debug");
		expect_open_denied(sys_phy);
		expect_open_denied("/proc/1/net/dev");
		expect_open_denied("/proc/kallsyms");
		expect_open_allowed("/dev/null");
		expect_open_allowed("/sys/class/net/lo/operstate");
		expect_open_allowed("/proc/self/net/dev");
		expect_open_allowed("/proc/self/net/dev");
		printf("ok warp denied-files dev_mem=EPERM dev_vfio=EPERM dev_rfkill=EPERM dev_vhci=EPERM debugfs=EPERM underlay_sysfs=EPERM underlay_procfs=EPERM\n");

		/* Allowed networking inside warp netns */
		run_tunnel_traffic_checks();

		/* Inheritance across fork + execve */
		gc = fork();
		if (gc < 0)
			die("fork grandchild: %s", strerror(errno));
		if (gc == 0) {
			char fd1[16], fd2[16], pids[16];
			char *const args[] = {
				(char *)self_exe,
				"--sealed-exec",
				fd1, fd2, pids,
				(char *)phy_dev,
				(char *)tun_dev,
				NULL
			};
			snprintf(fd1, sizeof(fd1), "%d", init_ns_fd);
			snprintf(fd2, sizeof(fd2), "%d", init_sock_fd);
			snprintf(pids, sizeof(pids), "%d", (int)sleeper_pid);
			execvp(self_exe, args);
			die("execvp(%s): %s", self_exe, strerror(errno));
		}
		if (waitpid(gc, &gc_status, 0) < 0 ||
		    !WIFEXITED(gc_status) || WEXITSTATUS(gc_status) != 0)
			die("sealed grandchild exec check failed (status=%d)",
			    gc_status);

		_exit(0);
	}

	if (waitpid(child, &status, 0) < 0 ||
	    !WIFEXITED(status) || WEXITSTATUS(status) != 0)
		die("sealed plane child failed (status=%d)", status);

	stop_child(sleeper_pid);
	stop_child(server_pid);
	close(underlay_wr_fd);
	close(seal_wr_fd);
	close(init_sock_fd);
	close(warp_ns_fd);
	close(init_ns_fd);
}

static void check_tx_drop(int sniffer, const char *phy_dev, const char *label,
			  uint16_t ethertype, const char *tag,
			  int phy_idx, const uint8_t *frame, size_t flen,
			  bool qdisc_bypass)
{
	long long drop_before = read_underlay_counter("dropped_packets");
	long long dev_drop_before = read_netdev_tx_dropped(phy_dev);

	drain_sniffer(sniffer);
	send_raw_l2(phy_idx, frame, flen, qdisc_bypass);
	if (sniffer_wait_tag(sniffer, ethertype, (const uint8_t *)tag,
			     strlen(tag), 150))
		die("allowlist leaked non-allowlisted frame: %s", label);

	long long drop_after = read_underlay_counter("dropped_packets");
	long long dev_drop_after = read_netdev_tx_dropped(phy_dev);

	if (drop_after <= drop_before || dev_drop_after <= dev_drop_before)
		die("drop counters did not advance for %s (warp %lld->%lld, dev %lld->%lld)",
		    label, drop_before, drop_after,
		    dev_drop_before, dev_drop_after);
}

static void check_tx_allow(int sniffer, const char *label,
			   uint16_t ethertype, const char *tag,
			   int phy_idx, const uint8_t *frame, size_t flen)
{
	long long allow_before = read_underlay_counter("allowed_packets");

	drain_sniffer(sniffer);
	send_raw_l2(phy_idx, frame, flen, false);
	if (!sniffer_wait_tag(sniffer, ethertype, (const uint8_t *)tag,
			      strlen(tag), 1500))
		die("allowlist dropped allowlisted frame: %s", label);

	long long allow_after = read_underlay_counter("allowed_packets");

	if (allow_after <= allow_before)
		die("allowed_packets did not advance for %s", label);
}

static void run_underlay_allowlist_test(const char *isp_ns_path,
					const char *phy_dev,
					const char *isp_dev)
{
	int init_ns_fd = open_ns("/proc/self/ns/net");
	int isp_ns_fd = open_ns(isp_ns_path);
	uint8_t phy_mac[6], isp_mac[6], bcast_mac[6];
	uint8_t frame[256];
	int phy_idx = get_ifindex_and_mac(phy_dev, phy_mac);
	int sniffer = open_sniffer_in_ns(isp_ns_fd, init_ns_fd, isp_dev, isp_mac);
	char cmd[128];
	size_t flen;
	long long drop_before, dev_drop_before, allow_before;

	memset(bcast_mac, 0xff, sizeof(bcast_mac));

	/* Configure allowlist on phy_dev from init_net with CAP_NET_ADMIN. */
	if (write_file_str(WARP_UNDERLAY_PATH, "reset_stats\n") < 0 ||
	    write_file_str(WARP_UNDERLAY_PATH, "clear_udp\n") < 0)
		die("underlay reset failed");

	snprintf(cmd, sizeof(cmd), "add_udp %s %u\n",
		 UNDERLAY_PEER_IP4, UNDERLAY_WG_PORT);
	if (write_file_str(WARP_UNDERLAY_PATH, cmd) < 0)
		die("add_udp failed");

	snprintf(cmd, sizeof(cmd), "add_udp6 %s %u\n",
		 UNDERLAY_PEER_IP6, UNDERLAY_WG_PORT);
	if (write_file_str(WARP_UNDERLAY_PATH, cmd) < 0)
		die("add_udp6 failed");

	snprintf(cmd, sizeof(cmd), "enable %s\n", phy_dev);
	if (write_file_str(WARP_UNDERLAY_PATH, cmd) < 0)
		die("enable %s failed", phy_dev);

	/* 1. Non-allowlisted IPv4 UDP via normal socket path */
	drop_before = read_underlay_counter("dropped_packets");
	dev_drop_before = read_netdev_tx_dropped(phy_dev);
	drain_sniffer(sniffer);
	send_inet_udp4(UNDERLAY_PEER_IP4, UNDERLAY_BAD_PORT, "DROP-SOCK-UDP-9999");
	if (sniffer_wait_tag(sniffer, ETH_P_IP,
			     (const uint8_t *)"DROP-SOCK-UDP-9999", 18, 150))
		die("non-allowlisted socket UDP leaked past allowlist");
	if (read_underlay_counter("dropped_packets") <= drop_before ||
	    read_netdev_tx_dropped(phy_dev) <= dev_drop_before)
		die("drop counters did not increment on socket UDP drop");

	/* 2. Non-allowlisted IPv4 UDP to wrong IP via PACKET_QDISC_BYPASS */
	flen = build_ipv4_udp_frame(frame, phy_mac, isp_mac,
				    UNDERLAY_LOCAL_IP4, UNDERLAY_WRONG_IP4,
				    40000, UNDERLAY_WG_PORT, "DROP-WRONG-IP4");
	check_tx_drop(sniffer, phy_dev, "wrong-ip4-qdisc-bypass", ETH_P_IP,
		      "DROP-WRONG-IP4", phy_idx, frame, flen, true);

	/* 3. Non-allowlisted IPv4 TCP SYN */
	flen = build_ipv4_tcp_frame(frame, phy_mac, isp_mac,
				    UNDERLAY_LOCAL_IP4, UNDERLAY_PEER_IP4,
				    40001, 80, "DROP-TCP-80");
	check_tx_drop(sniffer, phy_dev, "tcp-80", ETH_P_IP,
		      "DROP-TCP-80", phy_idx, frame, flen, false);

	/* 4. Non-allowlisted IPv4 ICMP Echo */
	flen = build_ipv4_icmp_frame(frame, phy_mac, isp_mac,
				     UNDERLAY_LOCAL_IP4, UNDERLAY_PEER_IP4,
				     "DROP-ICMP4-ECHO");
	check_tx_drop(sniffer, phy_dev, "icmp4-echo", ETH_P_IP,
		      "DROP-ICMP4-ECHO", phy_idx, frame, flen, false);

	/* 5. Non-allowlisted IPv6 ICMPv6 Echo */
	flen = build_ipv6_icmp_frame(frame, phy_mac, isp_mac,
				     UNDERLAY_LOCAL_IP6, UNDERLAY_PEER_IP6,
				     ICMPV6_ECHO_REQUEST, "DROP-ICMP6-ECHO");
	check_tx_drop(sniffer, phy_dev, "icmp6-echo", ETH_P_IPV6,
		      "DROP-ICMP6-ECHO", phy_idx, frame, flen, false);

	/* 6. Non-allowlisted custom Ethertype 0x88B5 */
	flen = build_simple_l2_frame(frame, phy_mac, isp_mac,
				     0x88B5, "DROP-ETH-88B5");
	check_tx_drop(sniffer, phy_dev, "ethertype-88b5", 0x88B5,
		      "DROP-ETH-88B5", phy_idx, frame, flen, false);

	/* 7. Allowlisted WireGuard outer IPv4 UDP via normal socket path */
	allow_before = read_underlay_counter("allowed_packets");
	drain_sniffer(sniffer);
	send_inet_udp4(UNDERLAY_PEER_IP4, UNDERLAY_WG_PORT, "ALLOW-WG-UDP4");
	if (!sniffer_wait_tag(sniffer, ETH_P_IP,
			      (const uint8_t *)"ALLOW-WG-UDP4", 13, 1500))
		die("allowlisted outer IPv4 UDP did not pass");
	if (read_underlay_counter("allowed_packets") <= allow_before)
		die("allowed_packets did not increment on outer IPv4 UDP");

	/* 8. Allowlisted WireGuard outer IPv6 UDP */
	flen = build_ipv6_udp_frame(frame, phy_mac, isp_mac,
				    UNDERLAY_LOCAL_IP6, UNDERLAY_PEER_IP6,
				    UNDERLAY_WG_PORT, UNDERLAY_WG_PORT,
				    "ALLOW-WG-UDP6");
	check_tx_allow(sniffer, "wg-outer-udp6", ETH_P_IPV6, "ALLOW-WG-UDP6",
		       phy_idx, frame, flen);

	/* 9. Allowlisted DHCPv4 (UDP 68 -> 67) */
	flen = build_ipv4_udp_frame(frame, phy_mac, bcast_mac,
				    "0.0.0.0", "255.255.255.255",
				    68, 67, "ALLOW-DHCPV4");
	check_tx_allow(sniffer, "dhcpv4", ETH_P_IP, "ALLOW-DHCPV4",
		       phy_idx, frame, flen);

	/* 10. Allowlisted DHCPv6 (UDP 546 -> 547) */
	flen = build_ipv6_udp_frame(frame, phy_mac, bcast_mac,
				    "fe80::1", "ff02::1:2",
				    546, 547, "ALLOW-DHCPV6");
	check_tx_allow(sniffer, "dhcpv6", ETH_P_IPV6, "ALLOW-DHCPV6",
		       phy_idx, frame, flen);

	/* 11. Allowlisted ARP (0x0806) */
	flen = build_simple_l2_frame(frame, phy_mac, bcast_mac,
				     ETH_P_ARP, "ALLOW-ARP-FRAME");
	check_tx_allow(sniffer, "arp", ETH_P_ARP, "ALLOW-ARP-FRAME",
		       phy_idx, frame, flen);

	/* 12. Allowlisted EAPOL / 802.1X (0x888E) */
	flen = build_simple_l2_frame(frame, phy_mac, isp_mac,
				     ETH_P_PAE, "ALLOW-EAPOL-8021X");
	check_tx_allow(sniffer, "eapol", ETH_P_PAE, "ALLOW-EAPOL-8021X",
		       phy_idx, frame, flen);

	/* 13. Allowlisted ICMPv6 Neighbor Solicitation (type 135) */
	flen = build_ipv6_icmp_frame(frame, phy_mac, isp_mac,
				     UNDERLAY_LOCAL_IP6, UNDERLAY_PEER_IP6,
				     135, "ALLOW-ICMP6-NS");
	check_tx_allow(sniffer, "icmp6-nd", ETH_P_IPV6, "ALLOW-ICMP6-NS",
		       phy_idx, frame, flen);

	printf("ok warp underlay-allowlist dropped=%lld allowed=%lld dev_tx_dropped=%lld\n",
	       read_underlay_counter("dropped_packets"),
	       read_underlay_counter("allowed_packets"),
	       read_netdev_tx_dropped(phy_dev));

	snprintf(cmd, sizeof(cmd), "disable %s\n", phy_dev);
	if (write_file_str(WARP_UNDERLAY_PATH, cmd) < 0 ||
	    write_file_str(WARP_UNDERLAY_PATH, "clear_udp\n") < 0)
		die("underlay cleanup failed");

	close(sniffer);
	close(isp_ns_fd);
	close(init_ns_fd);
}

int main(int argc, char **argv)
{
	char buf[256];

	setvbuf(stdout, NULL, _IOLBF, 0);

	if (argc >= 2 && strcmp(argv[1], "--sealed-exec") == 0)
		return run_sealed_exec_mode(argc, argv);

	if (argc == 6 && strcmp(argv[1], "--baseline") == 0) {
		run_unsealed_baseline(argv[2], argv[3], argv[4], argv[5], true);
		return 0;
	}

	if (argc != 6)
		die("usage: warp-lsm-test <warp_ns> <isp_ns> <phy_dev> <isp_dev> <tun_dev>");

	if (read_file_str(LSM_LIST_PATH, buf, sizeof(buf)) < 0 ||
	    strstr(buf, "warp") == NULL)
		die("warp LSM not active in %s: %s", LSM_LIST_PATH, buf);
	if (read_file_str(WARP_SEAL_PATH, buf, sizeof(buf)) < 0 ||
	    strncmp(buf, "unsealed", 8) != 0)
		die("expected inert unsealed state, got: %s", buf);
	if (read_underlay_counter("marked_devs") != 0)
		die("expected 0 marked underlay devs on boot");
	printf("ok warp inert-default lsm=active sealed=no marked_devs=0\n");

	run_unsealed_baseline(argv[1], argv[2], argv[3], argv[4], false);
	run_sealed_plane_test(argv[0], argv[1], argv[3], argv[5]);
	run_underlay_allowlist_test(argv[2], argv[3], argv[4]);

	return 0;
}
