// SPDX-License-Identifier: 0BSD
/*
 * Self-contained KVM boot test for Phase 1 Warp LSM and underlay TX allowlist.
 *
 * Usage:
 *   warp-lsm-test <warp_ns> <isp_ns> <phy_dev> <isp_dev> <tun_dev> [fwd_ns]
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
#include <linux/if_tun.h>
#include <linux/io_uring.h>
#include <linux/ip.h>
#include <linux/ipv6.h>
#include <linux/netlink.h>
#include <linux/prctl.h>
#include <linux/rtnetlink.h>
#include <linux/securebits.h>
#include <linux/tcp.h>
#include <linux/udp.h>
#include <linux/wireguard.h>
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
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/ptrace.h>
#include <sys/socket.h>
#include <sys/un.h>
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
#define UNDERLAY_WG_UNREG_PORT 51821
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
		if (strncmp(p, key, klen) == 0 &&
		    (p[klen] == '=' || p[klen] == ':')) {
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

		if (want_ethertype != 0 &&
		    ntohs(eth->h_proto) != want_ethertype)
			continue;
		if (!tag || tag_len == 0)
			return true;
		if (memmem(buf, (size_t)n, tag, tag_len) != NULL)
			return true;
	}
	return false;
}

static bool sniffer_wait_udp4(int s, const char *want_dst_ip,
			      uint16_t want_sport, uint16_t want_dport,
			      int timeout_ms)
{
	uint8_t buf[2048];
	struct in_addr dst_addr;
	int elapsed = 0;

	if (inet_pton(AF_INET, want_dst_ip, &dst_addr) != 1)
		die("inet_pton(%s)", want_dst_ip);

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
			die("sniffer udp4 poll: %s", strerror(errno));
		}
		if (r == 0) {
			elapsed += step;
			continue;
		}
		n = recv(s, buf, sizeof(buf), MSG_DONTWAIT);
		if (n < (ssize_t)(sizeof(struct ethhdr) + sizeof(struct iphdr)))
			continue;
		const struct ethhdr *eth = (const struct ethhdr *)buf;
		if (ntohs(eth->h_proto) != ETH_P_IP)
			continue;
		const struct iphdr *iph =
			(const struct iphdr *)(buf + sizeof(*eth));
		size_t ihl = (size_t)iph->ihl * 4;
		if (iph->version != 4 || ihl < sizeof(*iph) ||
		    iph->protocol != IPPROTO_UDP ||
		    (size_t)n < sizeof(*eth) + ihl + sizeof(struct udphdr))
			continue;
		const struct udphdr *uh =
			(const struct udphdr *)(buf + sizeof(*eth) + ihl);
		if (iph->daddr == dst_addr.s_addr &&
		    ntohs(uh->source) == want_sport &&
		    ntohs(uh->dest) == want_dport)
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
	if (len >= sizeof(struct ethhdr))
		sll.sll_protocol = ((const struct ethhdr *)frame)->h_proto;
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

static size_t wrap_vlan_8021q(uint8_t *out, const uint8_t *eth_frame,
			      size_t eth_len, uint16_t vid)
{
	uint16_t tpid = htons(ETH_P_8021Q);
	uint16_t tci = htons(vid & 0x0fff);

	memcpy(out, eth_frame, 12);
	memcpy(out + 12, &tpid, 2);
	memcpy(out + 14, &tci, 2);
	memcpy(out + 16, eth_frame + 12, eth_len - 12);
	return eth_len + 4;
}

static size_t build_ipv6_destopts_udp_frame(uint8_t *out,
					    const uint8_t src_mac[6],
					    const uint8_t dst_mac[6],
					    const char *src_ip,
					    const char *dst_ip,
					    uint16_t sport, uint16_t dport,
					    const char *payload)
{
	struct ethhdr *eth = (struct ethhdr *)out;
	struct ipv6hdr *ip6h = (struct ipv6hdr *)(out + sizeof(*eth));
	uint8_t *ext = (uint8_t *)(ip6h + 1);
	struct udphdr *uh = (struct udphdr *)(ext + 8);
	size_t plen = strlen(payload);
	uint8_t *data = (uint8_t *)(uh + 1);

	memcpy(eth->h_dest, dst_mac, 6);
	memcpy(eth->h_source, src_mac, 6);
	eth->h_proto = htons(ETH_P_IPV6);

	memset(ip6h, 0, sizeof(*ip6h));
	ip6h->version = 6;
	ip6h->payload_len = htons((uint16_t)(8 + sizeof(*uh) + plen));
	ip6h->nexthdr = 60; /* NEXTHDR_DEST */
	ip6h->hop_limit = 64;
	inet_pton(AF_INET6, src_ip, &ip6h->saddr);
	inet_pton(AF_INET6, dst_ip, &ip6h->daddr);

	memset(ext, 0, 8);
	ext[0] = IPPROTO_UDP; /* nexthdr */
	ext[1] = 0;           /* hdrlen = (0+1)*8 = 8 bytes */
	ext[2] = 1;           /* PadN */
	ext[3] = 4;

	uh->source = htons(sport);
	uh->dest = htons(dport);
	uh->len = htons((uint16_t)(sizeof(*uh) + plen));
	uh->check = 0;

	memcpy(data, payload, plen);
	return sizeof(*eth) + sizeof(*ip6h) + 8 + sizeof(*uh) + plen;
}

static size_t build_ipv6_frag_udp_frame(uint8_t *out,
					const uint8_t src_mac[6],
					const uint8_t dst_mac[6],
					const char *src_ip,
					const char *dst_ip,
					uint16_t sport, uint16_t dport,
					const char *payload)
{
	struct ethhdr *eth = (struct ethhdr *)out;
	struct ipv6hdr *ip6h = (struct ipv6hdr *)(out + sizeof(*eth));
	uint8_t *frag = (uint8_t *)(ip6h + 1);
	struct udphdr *uh = (struct udphdr *)(frag + 8);
	size_t plen = strlen(payload);
	uint8_t *data = (uint8_t *)(uh + 1);

	memcpy(eth->h_dest, dst_mac, 6);
	memcpy(eth->h_source, src_mac, 6);
	eth->h_proto = htons(ETH_P_IPV6);

	memset(ip6h, 0, sizeof(*ip6h));
	ip6h->version = 6;
	ip6h->payload_len = htons((uint16_t)(8 + sizeof(*uh) + plen));
	ip6h->nexthdr = 44; /* NEXTHDR_FRAGMENT */
	ip6h->hop_limit = 64;
	inet_pton(AF_INET6, src_ip, &ip6h->saddr);
	inet_pton(AF_INET6, dst_ip, &ip6h->daddr);

	memset(frag, 0, 8);
	frag[0] = IPPROTO_UDP;
	frag[7] = 1;

	uh->source = htons(sport);
	uh->dest = htons(dport);
	uh->len = htons((uint16_t)(sizeof(*uh) + plen));
	uh->check = 0;

	memcpy(data, payload, plen);
	return sizeof(*eth) + sizeof(*ip6h) + 8 + sizeof(*uh) + plen;
}

static size_t build_ipv6_routing_udp_frame(uint8_t *out,
					   const uint8_t src_mac[6],
					   const uint8_t dst_mac[6],
					   const char *src_ip,
					   const char *dst_ip,
					   uint16_t sport, uint16_t dport,
					   const char *payload)
{
	struct ethhdr *eth = (struct ethhdr *)out;
	struct ipv6hdr *ip6h = (struct ipv6hdr *)(out + sizeof(*eth));
	uint8_t *rth = (uint8_t *)(ip6h + 1);
	struct udphdr *uh = (struct udphdr *)(rth + 24);
	size_t plen = strlen(payload);
	uint8_t *data = (uint8_t *)(uh + 1);

	memcpy(eth->h_dest, dst_mac, 6);
	memcpy(eth->h_source, src_mac, 6);
	eth->h_proto = htons(ETH_P_IPV6);

	memset(ip6h, 0, sizeof(*ip6h));
	ip6h->version = 6;
	ip6h->payload_len = htons((uint16_t)(24 + sizeof(*uh) + plen));
	ip6h->nexthdr = 43; /* NEXTHDR_ROUTING */
	ip6h->hop_limit = 64;
	inet_pton(AF_INET6, src_ip, &ip6h->saddr);
	inet_pton(AF_INET6, dst_ip, &ip6h->daddr);

	memset(rth, 0, 24);
	rth[0] = IPPROTO_UDP;
	rth[1] = 2;
	rth[2] = 0;
	rth[3] = 1;
	inet_pton(AF_INET6, "2001:db8::99", rth + 8);

	uh->source = htons(sport);
	uh->dest = htons(dport);
	uh->len = htons((uint16_t)(sizeof(*uh) + plen));
	uh->check = 0;

	memcpy(data, payload, plen);
	return sizeof(*eth) + sizeof(*ip6h) + 24 + sizeof(*uh) + plen;
}

static size_t build_eapol_frame(uint8_t *out, const uint8_t src_mac[6],
				const uint8_t dst_mac[6], uint8_t ver,
				uint8_t type, const char *payload)
{
	struct ethhdr *eth = (struct ethhdr *)out;
	uint8_t *hdr = out + sizeof(*eth);
	size_t plen = strlen(payload);

	memcpy(eth->h_dest, dst_mac, 6);
	memcpy(eth->h_source, src_mac, 6);
	eth->h_proto = htons(ETH_P_PAE);

	hdr[0] = ver;
	hdr[1] = type;
	hdr[2] = (uint8_t)((plen >> 8) & 0xff);
	hdr[3] = (uint8_t)(plen & 0xff);
	memcpy(hdr + 4, payload, plen);
	return sizeof(*eth) + 4 + plen;
}

static void send_inet_udp4_sock(int s, const char *dst_ip, uint16_t dport,
				const char *payload)
{
	struct sockaddr_in dst;

	memset(&dst, 0, sizeof(dst));
	dst.sin_family = AF_INET;
	dst.sin_port = htons(dport);
	if (inet_pton(AF_INET, dst_ip, &dst.sin_addr) != 1)
		die("inet_pton(%s)", dst_ip);
	if (sendto(s, payload, strlen(payload), 0,
		   (struct sockaddr *)&dst, sizeof(dst)) < 0)
		die("sendto(%s:%u): %s", dst_ip, dport, strerror(errno));
}

static void send_inet_udp4(const char *dst_ip, uint16_t dport,
			   const char *payload)
{
	int s = socket(AF_INET, SOCK_DGRAM, 0);

	if (s < 0)
		die("socket(AF_INET, SOCK_DGRAM): %s", strerror(errno));
	send_inet_udp4_sock(s, dst_ip, dport, payload);
	close(s);
}

static int try_sqpoll_setup(void)
{
	struct io_uring_params p;

	memset(&p, 0, sizeof(p));
	p.flags = IORING_SETUP_SQPOLL;
	p.sq_thread_idle = 100;
	return (int)syscall(SYS_io_uring_setup, 8U, &p);
}

static int try_move_dev_netns(const char *ifname, int target_ns_fd)
{
	struct {
		struct nlmsghdr nlh;
		struct ifinfomsg ifi;
		char attrbuf[64];
	} req;
	struct {
		struct nlmsghdr nlh;
		struct nlmsgerr err;
	} resp;
	struct rtattr *rta;
	uint8_t mac[6];
	int nl, ifindex;
	ssize_t n;

	ifindex = get_ifindex_and_mac(ifname, mac);

	nl = socket(AF_NETLINK, SOCK_RAW, NETLINK_ROUTE);
	if (nl < 0)
		die("rtnl netns move socket: %s", strerror(errno));

	memset(&req, 0, sizeof(req));
	req.nlh.nlmsg_type = RTM_NEWLINK;
	req.nlh.nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK;
	req.nlh.nlmsg_seq = 1;
	req.ifi.ifi_family = AF_UNSPEC;
	req.ifi.ifi_index = ifindex;

	rta = (struct rtattr *)req.attrbuf;
	rta->rta_type = IFLA_NET_NS_FD;
	rta->rta_len = RTA_LENGTH(sizeof(int));
	memcpy(RTA_DATA(rta), &target_ns_fd, sizeof(int));

	req.nlh.nlmsg_len = NLMSG_LENGTH(sizeof(req.ifi)) + RTA_ALIGN(rta->rta_len);

	if (send(nl, &req, req.nlh.nlmsg_len, 0) < 0) {
		int e = errno;
		close(nl);
		return -e;
	}
	n = recv(nl, &resp, sizeof(resp), 0);
	close(nl);
	if (n < (ssize_t)sizeof(resp))
		die("short rtnl ack on netns move");
	return resp.err.error;
}

static void expect_open_not_lsm_denied(const char *path)
{
	int fd = open(path, O_RDONLY);
	int err = errno;

	if (fd >= 0) {
		close(fd);
		return;
	}
	if (err == EPERM || err == EACCES)
		die("unsealed open(%s) unexpectedly denied by LSM: %s",
		    path, strerror(err));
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
	expect_open_allowed("/dev/kmsg");
	expect_open_not_lsm_denied("/dev/vfio/vfio");
	expect_open_not_lsm_denied("/dev/rfkill");
	expect_open_not_lsm_denied("/dev/vhci");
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

static int send_genl_lookup(int nl, const char *family_name)
{
	struct {
		struct nlmsghdr nlh;
		struct genlmsghdr genl;
		char attrbuf[64];
	} req;
	struct nlattr *nla;
	size_t namelen = strlen(family_name) + 1;

	memset(&req, 0, sizeof(req));
	req.nlh.nlmsg_type = GENL_ID_CTRL;
	req.nlh.nlmsg_flags = NLM_F_REQUEST;
	req.nlh.nlmsg_seq = 1;
	req.genl.cmd = CTRL_CMD_GETFAMILY;
	req.genl.version = 1;

	nla = (struct nlattr *)req.attrbuf;
	nla->nla_type = CTRL_ATTR_FAMILY_NAME;
	nla->nla_len = (uint16_t)(NLA_HDRLEN + namelen);
	memcpy((char *)nla + NLA_HDRLEN, family_name, namelen);

	req.nlh.nlmsg_len = NLMSG_LENGTH(GENL_HDRLEN) +
			    NLA_ALIGN(nla->nla_len);
	return (int)send(nl, &req, req.nlh.nlmsg_len, 0);
}

static int resolve_genl_id(int nl, const char *family_name)
{
	uint8_t resp[1024];
	ssize_t n;
	struct nlmsghdr *nlh;
	struct nlattr *nla;
	int rem;

	if (send_genl_lookup(nl, family_name) < 0)
		return -errno;
	n = recv(nl, resp, sizeof(resp), 0);
	if (n < (ssize_t)(NLMSG_HDRLEN + GENL_HDRLEN))
		return -EPROTO;
	nlh = (struct nlmsghdr *)resp;
	if (nlh->nlmsg_type == NLMSG_ERROR)
		return -EPERM;

	rem = (int)nlh->nlmsg_len - (NLMSG_HDRLEN + GENL_HDRLEN);
	nla = (struct nlattr *)(resp + NLMSG_HDRLEN + GENL_HDRLEN);
	while (rem >= (int)NLA_HDRLEN && nla->nla_len >= NLA_HDRLEN &&
	       (int)nla->nla_len <= rem) {
		if (nla->nla_type == CTRL_ATTR_FAMILY_ID &&
		    nla->nla_len >= NLA_HDRLEN + 2) {
			uint16_t id;
			memcpy(&id, (const uint8_t *)nla + NLA_HDRLEN, 2);
			return (int)id;
		}
		int step = (int)NLA_ALIGN(nla->nla_len);
		if (step <= 0 || step > rem)
			break;
		nla = (struct nlattr *)((uint8_t *)nla + step);
		rem -= step;
	}
	return -ENOENT;
}

static int resolve_warp_genl_id(int nl)
{
	return resolve_genl_id(nl, "warp");
}

static struct nlattr *nl_put_attr(uint8_t *buf, size_t *off, uint16_t type,
				  const void *data, size_t len)
{
	struct nlattr *nla = (struct nlattr *)(buf + *off);

	nla->nla_type = type;
	nla->nla_len = (uint16_t)(NLA_HDRLEN + len);
	if (len > 0 && data)
		memcpy((uint8_t *)nla + NLA_HDRLEN, data, len);
	*off += NLA_ALIGN(nla->nla_len);
	return nla;
}

static void configure_wg_device(const char *ifname, uint8_t priv_byte,
				uint8_t peer_byte, uint16_t listen_port,
				const char *peer_ip, uint16_t peer_port)
{
	uint8_t buf[1024];
	uint8_t resp[256];
	uint8_t privkey[WG_KEY_LEN], peerkey[WG_KEY_LEN];
	struct sockaddr_in ep;
	struct in_addr any_addr;
	struct nlmsghdr *nlh;
	struct genlmsghdr *genl;
	struct nlattr *peers_nest, *peer0_nest, *aips_nest, *aip0_nest;
	uint32_t dev_flags = WGDEVICE_F_REPLACE_PEERS;
	uint32_t peer_flags = WGPEER_F_REPLACE_ALLOWEDIPS;
	uint16_t aip_fam = AF_INET;
	uint8_t aip_cidr = 0;
	size_t off;
	int nl, fam_id;
	ssize_t n;

	memset(privkey, priv_byte, sizeof(privkey));
	memset(peerkey, peer_byte, sizeof(peerkey));
	memset(&ep, 0, sizeof(ep));
	ep.sin_family = AF_INET;
	ep.sin_port = htons(peer_port);
	if (inet_pton(AF_INET, peer_ip, &ep.sin_addr) != 1)
		die("wg endpoint inet_pton(%s)", peer_ip);
	memset(&any_addr, 0, sizeof(any_addr));

	nl = socket(AF_NETLINK, SOCK_RAW, NETLINK_GENERIC);
	if (nl < 0)
		die("wg genl socket: %s", strerror(errno));
	fam_id = resolve_genl_id(nl, WG_GENL_NAME);
	if (fam_id <= 0)
		die("resolve wireguard genl family failed: %d", fam_id);

	memset(buf, 0, sizeof(buf));
	nlh = (struct nlmsghdr *)buf;
	nlh->nlmsg_type = (uint16_t)fam_id;
	nlh->nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK;
	nlh->nlmsg_seq = 10;
	genl = (struct genlmsghdr *)(buf + NLMSG_HDRLEN);
	genl->cmd = WG_CMD_SET_DEVICE;
	genl->version = WG_GENL_VERSION;
	off = NLMSG_HDRLEN + GENL_HDRLEN;

	nl_put_attr(buf, &off, WGDEVICE_A_IFNAME, ifname, strlen(ifname) + 1);
	nl_put_attr(buf, &off, WGDEVICE_A_FLAGS, &dev_flags, sizeof(dev_flags));
	nl_put_attr(buf, &off, WGDEVICE_A_PRIVATE_KEY, privkey, sizeof(privkey));
	nl_put_attr(buf, &off, WGDEVICE_A_LISTEN_PORT, &listen_port,
		    sizeof(listen_port));

	peers_nest = nl_put_attr(buf, &off, WGDEVICE_A_PEERS | NLA_F_NESTED,
				 NULL, 0);
	peer0_nest = nl_put_attr(buf, &off, 0 | NLA_F_NESTED, NULL, 0);
	nl_put_attr(buf, &off, WGPEER_A_PUBLIC_KEY, peerkey, sizeof(peerkey));
	nl_put_attr(buf, &off, WGPEER_A_FLAGS, &peer_flags, sizeof(peer_flags));
	nl_put_attr(buf, &off, WGPEER_A_ENDPOINT, &ep, sizeof(ep));

	aips_nest = nl_put_attr(buf, &off, WGPEER_A_ALLOWEDIPS | NLA_F_NESTED,
				NULL, 0);
	aip0_nest = nl_put_attr(buf, &off, 0 | NLA_F_NESTED, NULL, 0);
	nl_put_attr(buf, &off, WGALLOWEDIP_A_FAMILY, &aip_fam, sizeof(aip_fam));
	nl_put_attr(buf, &off, WGALLOWEDIP_A_IPADDR, &any_addr,
		    sizeof(any_addr));
	nl_put_attr(buf, &off, WGALLOWEDIP_A_CIDR_MASK, &aip_cidr,
		    sizeof(aip_cidr));

	aip0_nest->nla_len = (uint16_t)(buf + off - (uint8_t *)aip0_nest);
	aips_nest->nla_len = (uint16_t)(buf + off - (uint8_t *)aips_nest);
	peer0_nest->nla_len = (uint16_t)(buf + off - (uint8_t *)peer0_nest);
	peers_nest->nla_len = (uint16_t)(buf + off - (uint8_t *)peers_nest);
	nlh->nlmsg_len = (uint32_t)off;

	if (send(nl, buf, off, 0) != (ssize_t)off)
		die("wg set %s send: %s", ifname, strerror(errno));
	n = recv(nl, resp, sizeof(resp), 0);
	close(nl);
	if (n < (ssize_t)sizeof(struct nlmsghdr))
		die("wg set %s short ack", ifname);
	nlh = (struct nlmsghdr *)resp;
	if (nlh->nlmsg_type == NLMSG_ERROR) {
		struct nlmsgerr *err = (struct nlmsgerr *)NLMSG_DATA(nlh);
		if (err->error < 0)
			die("wg set %s failed: %s", ifname,
			    strerror(-err->error));
	}
}

static int send_warp_portal_cmd_attr(int nl, uint16_t fam_id, uint8_t cmd,
				     uint16_t attr_type, const char *attr_val)
{
	struct {
		struct nlmsghdr nlh;
		struct genlmsghdr genl;
		char attrbuf[128];
	} req;
	uint8_t resp[1024];
	struct nlmsghdr *rnlh;
	ssize_t n;

	memset(&req, 0, sizeof(req));
	req.nlh.nlmsg_type = fam_id;
	req.nlh.nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK;
	req.nlh.nlmsg_seq = 2;
	req.genl.cmd = cmd;
	req.genl.version = 1;
	req.nlh.nlmsg_len = NLMSG_LENGTH(GENL_HDRLEN);

	if (attr_val) {
		struct nlattr *nla = (struct nlattr *)req.attrbuf;
		size_t vlen = strlen(attr_val) + 1;

		nla->nla_type = attr_type;
		nla->nla_len = (uint16_t)(NLA_HDRLEN + vlen);
		memcpy((char *)nla + NLA_HDRLEN, attr_val, vlen);
		req.nlh.nlmsg_len += NLA_ALIGN(nla->nla_len);
	}

	if (send(nl, &req, req.nlh.nlmsg_len, 0) < 0)
		return -1;
	n = recv(nl, resp, sizeof(resp), 0);
	if (n < (ssize_t)NLMSG_HDRLEN)
		return -1;
	rnlh = (struct nlmsghdr *)resp;
	if (rnlh->nlmsg_type == NLMSG_ERROR) {
		struct nlmsgerr *err = (struct nlmsgerr *)NLMSG_DATA(rnlh);

		if (err->error < 0) {
			errno = -err->error;
			return -1;
		}
		return 0;
	}
	/* Drain the trailing ACK message when a reply payload preceded it */
	{
		struct pollfd pfd = { .fd = nl, .events = POLLIN };
		if (poll(&pfd, 1, 50) > 0)
			(void)recv(nl, resp, sizeof(resp), MSG_DONTWAIT);
	}
	return 0;
}

static int send_warp_portal_cmd(int nl, uint16_t fam_id, uint8_t cmd,
				const char *submit_vals)
{
	return send_warp_portal_cmd_attr(nl, fam_id, cmd, 4, submit_vals);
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
	int scm_pair[2];
	int host_unix_srv;
	struct sockaddr_un host_un;
	pid_t server_pid = start_tunnel_echo_servers(&ready_r);
	pid_t sleeper_pid = start_sleeper();
	char ready_ch = 0;
	pid_t child;
	int status = 0;

	if (init_sock_fd < 0 || seal_wr_fd < 0 || underlay_wr_fd < 0)
		die("pre-seal fd setup failed: %s", strerror(errno));
	if (socketpair(AF_UNIX, SOCK_SEQPACKET, 0, scm_pair) < 0)
		die("socketpair: %s", strerror(errno));

	/* Unsealed host AF_UNIX listener for cross-plane connect denial test */
	unlink("/tmp/warp-host-unix.sock");
	host_unix_srv = socket(AF_UNIX, SOCK_STREAM, 0);
	if (host_unix_srv < 0)
		die("host unix listener socket: %s", strerror(errno));
	memset(&host_un, 0, sizeof(host_un));
	host_un.sun_family = AF_UNIX;
	strncpy(host_un.sun_path, "/tmp/warp-host-unix.sock",
		sizeof(host_un.sun_path) - 1);
	if (bind(host_unix_srv, (struct sockaddr *)&host_un, sizeof(host_un)) < 0 ||
	    listen(host_unix_srv, 4) < 0)
		die("host unix listener bind/listen: %s", strerror(errno));
	chmod("/tmp/warp-host-unix.sock", 0777);

	if (read(ready_r, &ready_ch, 1) != 1 || ready_ch != 'R')
		die("tunnel echo server failed to start");
	close(ready_r);

	/* Sealing in init_net must be refused with EINVAL. */
	if (write_file_str(WARP_SEAL_PATH, "seal\n") != -EINVAL)
		die("seal in init_net was not rejected with EINVAL");

	/* F-10: Unprivileged non-plane caller MUST be denied all portal genl cmds */
	{
		pid_t unpriv = fork();
		int up_st = 0;

		if (unpriv < 0)
			die("fork unpriv genl child: %s", strerror(errno));
		if (unpriv == 0) {
			int nl, fid;

			if (setgid(65534) < 0 || setuid(65534) < 0)
				die("drop privs for genl test: %s",
				    strerror(errno));
			nl = socket(AF_NETLINK, SOCK_RAW, NETLINK_GENERIC);
			if (nl < 0)
				die("unpriv genl socket: %s", strerror(errno));
			fid = resolve_warp_genl_id(nl);
			if (fid <= 0)
				die("unpriv genl resolve warp failed: %d", fid);
			EXPECT_DENIED("unpriv WARP_PORTAL_GET",
				      send_warp_portal_cmd(nl, (uint16_t)fid,
							   1, NULL));
			EXPECT_DENIED("unpriv WARP_PORTAL_SUBMIT",
				      send_warp_portal_cmd(nl, (uint16_t)fid,
							   2, "spoof=1"));
			EXPECT_DENIED("unpriv WARP_PORTAL_STATUS",
				      send_warp_portal_cmd(nl, (uint16_t)fid,
							   3, NULL));
			close(nl);
			_exit(0);
		}
		if (waitpid(unpriv, &up_st, 0) < 0 ||
		    !WIFEXITED(up_st) || WEXITSTATUS(up_st) != 0)
			die("unpriv genl spoof check failed (status=%d)", up_st);
		printf("ok warp f10-unpriv-genl get=EPERM submit=EPERM status=EPERM\n");
	}

	/* F-01: Pre-seal refusals (SQPOLL, /dev/kmsg, /proc/1/mem, pre-mapped PACKET_RX_RING, underlay O_WRONLY) */
	for (int mode = 0; mode < 5; mode++) {
		pid_t pre_c = fork();
		int pre_st = 0;

		if (pre_c < 0)
			die("fork pre-seal mode %d: %s", mode, strerror(errno));
		if (pre_c == 0) {
			int fd = -1;
			void *ring = MAP_FAILED;

			if (mode != 4)
				close(underlay_wr_fd);
			if (setns(warp_ns_fd, CLONE_NEWNET) < 0)
				die("pre_c setns(warp): %s", strerror(errno));
			if (mode == 0) {
				fd = try_sqpoll_setup();
				if (fd < 0)
					die("pre-seal SQPOLL setup failed: %s",
					    strerror(errno));
			} else if (mode == 1) {
				fd = open("/dev/kmsg", O_RDONLY | O_NONBLOCK);
				if (fd < 0)
					die("pre-seal open /dev/kmsg: %s",
					    strerror(errno));
			} else if (mode == 2) {
				fd = open("/proc/1/mem", O_RDONLY);
				if (fd < 0)
					die("pre-seal open /proc/1/mem: %s",
					    strerror(errno));
			} else if (mode == 3) {
				struct tpacket_req req = {
					.tp_block_size = 4096,
					.tp_block_nr = 2,
					.tp_frame_size = 2048,
					.tp_frame_nr = 4,
				};
				fd = socket(AF_PACKET, SOCK_RAW,
					    htons(ETH_P_ALL));
				if (fd < 0 ||
				    setsockopt(fd, SOL_PACKET, PACKET_RX_RING,
					       &req, sizeof(req)) < 0)
					die("pre-seal PACKET_RX_RING setup: %s",
					    strerror(errno));
				ring = mmap(NULL,
					    req.tp_block_size * req.tp_block_nr,
					    PROT_READ | PROT_WRITE,
					    MAP_SHARED, fd, 0);
				if (ring == MAP_FAILED)
					die("pre-seal PACKET_RX_RING mmap: %s",
					    strerror(errno));
			}
			errno = 0;
			if (write(seal_wr_fd, "seal\n", 5) >= 0 ||
			    errno != EBUSY)
				die("pre-seal mode %d did not fail EBUSY (errno=%d)",
				    mode, errno);
			if (ring != MAP_FAILED)
				munmap(ring, 8192);
			if (fd >= 0)
				close(fd);
			_exit(0);
		}
		if (waitpid(pre_c, &pre_st, 0) < 0 ||
		    !WIFEXITED(pre_st) || WEXITSTATUS(pre_st) != 0)
			die("pre-seal mode %d child failed (status=%d)",
			    mode, pre_st);
	}

	child = fork();
	if (child < 0)
		die("fork sealed child: %s", strerror(errno));
	if (child == 0) {
		char buf[128], sys_phy[128], sys_tun[128];
		struct sockaddr_in dst;
		struct sockaddr_ll sll;
		struct cap_user_header ch = { 0x20080522, 0 };
		struct cap_user_data cd[2];
		struct stat st_hl;
		struct tpacket_req rx_req = {
			.tp_block_size = 4096,
			.tp_block_nr = 2,
			.tp_frame_size = 2048,
			.tp_frame_nr = 4,
		};
		pid_t gc;
		int gc_status = 0, nl, r, inplane_pkt_fd, one = 1;
		int warp_fam_id, u_cli, in_pair[2];
		uint8_t dummy_pkt[64] = { 0 };
		char dummy_mod[16] = { 0 };

		close(scm_pair[0]);
		close(host_unix_srv);
		close(underlay_wr_fd);

		if (setns(warp_ns_fd, CLONE_NEWNET) < 0)
			die("child setns(warp): %s", strerror(errno));

		/* Open an in-plane AF_PACKET with PACKET_RX_RING BEFORE seal */
		inplane_pkt_fd = socket(AF_PACKET, SOCK_RAW, htons(ETH_P_ALL));
		if (inplane_pkt_fd < 0)
			die("pre-seal in-plane AF_PACKET: %s", strerror(errno));
		if (setsockopt(inplane_pkt_fd, SOL_PACKET, PACKET_RX_RING,
			       &rx_req, sizeof(rx_req)) < 0)
			die("pre-seal PACKET_RX_RING setsockopt: %s",
			    strerror(errno));
		{
			uint8_t tun_mac[6];
			memset(&sll, 0, sizeof(sll));
			sll.sll_family = AF_PACKET;
			sll.sll_ifindex = get_ifindex_and_mac(tun_dev, tun_mac);
		}
		if (bind(inplane_pkt_fd, (struct sockaddr *)&sll, sizeof(sll)) < 0)
			die("pre-seal in-plane AF_PACKET bind: %s",
			    strerror(errno));

		/* Now seal the child into the warp plane while keeping uid 0. */
		if (write(seal_wr_fd, "seal\n", 5) != 5)
			die("child seal write failed: %s", strerror(errno));

		if (getuid() != 0 || geteuid() != 0)
			die("sealed child is not uid 0");
		if (read_file_str(WARP_SEAL_PATH, buf, sizeof(buf)) < 0 ||
		    strncmp(buf, "sealed id=", 10) != 0)
			die("unexpected seal status: %s", buf);
		printf("ok warp sealed uid=0 status=%s", buf);

		/* F-01: pre-opened packet socket, PACKET_RX_RING mmap, AF_UNIX, SQPOLL */
		EXPECT_DENIED("pre-opened in-plane AF_PACKET sendto",
			      sendto(inplane_pkt_fd, dummy_pkt, sizeof(dummy_pkt),
				     0, (struct sockaddr *)&sll, sizeof(sll)));
		EXPECT_DENIED("pre-opened in-plane AF_PACKET recvfrom",
			      recvfrom(inplane_pkt_fd, dummy_pkt,
				       sizeof(dummy_pkt), MSG_DONTWAIT,
				       NULL, NULL));
		EXPECT_DENIED("pre-opened in-plane AF_PACKET setsockopt",
			      setsockopt(inplane_pkt_fd, SOL_PACKET,
					 PACKET_QDISC_BYPASS, &one, sizeof(one)));
		EXPECT_DENIED("post-seal PACKET_RX_RING mmap",
			      (long)mmap(NULL,
					 rx_req.tp_block_size * rx_req.tp_block_nr,
					 PROT_READ | PROT_WRITE, MAP_SHARED,
					 inplane_pkt_fd, 0) == (long)MAP_FAILED
				      ? -1L : 0L);
		EXPECT_DENIED("pre-opened init_net sock recvfrom",
			      recvfrom(init_sock_fd, dummy_pkt,
				       sizeof(dummy_pkt), MSG_DONTWAIT,
				       NULL, NULL));
		EXPECT_DENIED("post-seal io_uring SQPOLL",
			      try_sqpoll_setup());
		close(inplane_pkt_fd);

		/* F-01: cross-plane AF_UNIX send & connect MUST fail with EPERM */
		EXPECT_DENIED("pre-seal init_net AF_UNIX send",
			      send(scm_pair[1], "X", 1, 0));
		close(scm_pair[1]);

		u_cli = socket(AF_UNIX, SOCK_STREAM, 0);
		if (u_cli < 0)
			die("in-plane AF_UNIX client socket: %s",
			    strerror(errno));
		EXPECT_DENIED("cross-plane AF_UNIX connect to host",
			      connect(u_cli, (struct sockaddr *)&host_un,
				      sizeof(host_un)));
		close(u_cli);

		/* Intra-plane AF_UNIX created inside W MUST still work */
		if (socketpair(AF_UNIX, SOCK_STREAM, 0, in_pair) < 0 ||
		    send(in_pair[0], "OK", 2, 0) != 2 ||
		    recv(in_pair[1], buf, 2, 0) != 2 ||
		    memcmp(buf, "OK", 2) != 0)
			die("intra-plane AF_UNIX failed inside sealed W");
		close(in_pair[0]);
		close(in_pair[1]);
		printf("ok warp f01-preopen-sqpoll pre_pkt=EPERM rxring_mmap=EPERM pre_seal_guards=EBUSY cross_unix=EPERM intra_unix=pass post_sqpoll=EPERM\n");

		/* Immutability and privilege-widening refusals */
		EXPECT_DENIED("re-seal pre-opened fd",
			      write(seal_wr_fd, "seal\n", 5));
		EXPECT_DENIED("open seal O_WRONLY",
			      open(WARP_SEAL_PATH, O_WRONLY));
		EXPECT_DENIED("open underlay O_RDONLY",
			      open(WARP_UNDERLAY_PATH, O_RDONLY));
		EXPECT_DENIED("open underlay O_WRONLY",
			      open(WARP_UNDERLAY_PATH, O_WRONLY));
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
		warp_fam_id = resolve_warp_genl_id(nl);
		if (warp_fam_id <= 0)
			die("sealed genl resolve warp failed: %d", warp_fam_id);
		if (send_warp_portal_cmd(nl, (uint16_t)warp_fam_id, 1, NULL) < 0)
			die("sealed WARP_PORTAL_GET failed: %s", strerror(errno));
		EXPECT_DENIED("sealed W portal origin spoof",
			      send_warp_portal_cmd_attr(nl,
							(uint16_t)warp_fam_id,
							1, 2,
							"https://spoof.test"));
		if (send_warp_portal_cmd(nl, (uint16_t)warp_fam_id, 2,
					 "user=guest") < 0)
			die("sealed WARP_PORTAL_SUBMIT failed: %s",
			    strerror(errno));
		if (send_warp_portal_cmd(nl, (uint16_t)warp_fam_id, 3, NULL) < 0)
			die("sealed WARP_PORTAL_STATUS failed: %s",
			    strerror(errno));
		EXPECT_DENIED("genl warp unknown cmd 99",
			      send_warp_portal_cmd(nl, (uint16_t)warp_fam_id,
						   99, NULL));
		close(nl);
		printf("ok warp denied-sockets af_packet=EPERM raw=EPERM nl_nf=EPERM rtnl_newlink=EPERM genl_nl80211=EPERM genl_warp_portal=pass rtnl_getlink=pass\n");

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

		/* F-02 & F-05: Inode rdev allowlist (including hard links) + identity isolation */
		snprintf(sys_phy, sizeof(sys_phy),
			 "/sys/class/net/%s/address", phy_dev);
		(void)sys_tun;
		if (stat("/dev/warp-hl-vfio", &st_hl) < 0 || st_hl.st_nlink < 2)
			die("/dev/warp-hl-vfio missing or not a real hard link");
		expect_open_denied("/dev/mem");
		expect_open_denied("/dev/kmem");
		expect_open_denied("/dev/port");
		expect_open_denied("/dev/kmsg");
		expect_open_denied("/dev/vfio/vfio");
		expect_open_denied("/dev/warp-hl-vfio");
		expect_open_denied("/dev/rtc_warp_test");
		expect_open_denied("/dev/warp-hl-rtc");
		expect_open_denied("/tmp/warp-hl-rtc");
		expect_open_denied("/dev/rfkill");
		expect_open_denied("/dev/vhci");
		expect_open_denied("/sys/kernel/debug");
		expect_open_denied(sys_phy);
		expect_open_denied("/sys/class/net");
		expect_open_denied("/sys/devices/system");
		expect_open_denied("/proc/1/net/dev");
		expect_open_denied("/proc/1/cmdline");
		expect_open_denied("/proc/kallsyms");
		expect_open_allowed("/dev/null");
		expect_open_allowed("/sys/class/net/lo/operstate");
		expect_open_allowed("/proc/self/net/dev");
		printf("ok warp denied-files dev_mem=EPERM dev_vfio=EPERM hardlink_vfio=EPERM hardlink_rtc=EPERM dev_rfkill=EPERM dev_vhci=EPERM debugfs=EPERM underlay_sysfs=EPERM sys_net_dir=EPERM proc1_cmdline=EPERM\n");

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

	close(scm_pair[1]);
	close(scm_pair[0]);

	if (waitpid(child, &status, 0) < 0 ||
	    !WIFEXITED(status) || WEXITSTATUS(status) != 0)
		die("sealed plane child failed (status=%d)", status);

	stop_child(sleeper_pid);
	stop_child(server_pid);
	close(host_unix_srv);
	unlink("/tmp/warp-host-unix.sock");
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

static void run_tun_arp_spoof_test(void)
{
	struct ifreq ifr;
	struct sockaddr_in sin;
	int tun_fd, ctl_s, raw_s, one = 1;
	uint8_t pkt[64];
	struct iphdr *iph = (struct iphdr *)pkt;
	struct udphdr *uh = (struct udphdr *)(iph + 1);
	struct pollfd pfd;
	long long drop_before, dev_drop_before;

	tun_fd = open("/dev/net/tun", O_RDWR | O_NONBLOCK);
	if (tun_fd < 0)
		die("open(/dev/net/tun): %s", strerror(errno));

	memset(&ifr, 0, sizeof(ifr));
	ifr.ifr_flags = IFF_TUN | IFF_NO_PI;
	strncpy(ifr.ifr_name, "warp_tun_l3", IFNAMSIZ - 1);
	if (ioctl(tun_fd, TUNSETIFF, &ifr) < 0)
		die("ioctl(TUNSETIFF): %s", strerror(errno));

	ctl_s = socket(AF_INET, SOCK_DGRAM, 0);
	if (ctl_s < 0)
		die("tun ctl socket: %s", strerror(errno));

	memset(&sin, 0, sizeof(sin));
	sin.sin_family = AF_INET;
	inet_pton(AF_INET, "10.88.0.1", &sin.sin_addr);
	memcpy(&ifr.ifr_addr, &sin, sizeof(sin));
	if (ioctl(ctl_s, SIOCSIFADDR, &ifr) < 0)
		die("SIOCSIFADDR warp_tun_l3: %s", strerror(errno));

	inet_pton(AF_INET, "255.255.255.0", &sin.sin_addr);
	memcpy(&ifr.ifr_netmask, &sin, sizeof(sin));
	if (ioctl(ctl_s, SIOCSIFNETMASK, &ifr) < 0)
		die("SIOCSIFNETMASK warp_tun_l3: %s", strerror(errno));

	if (ioctl(ctl_s, SIOCGIFFLAGS, &ifr) < 0)
		die("SIOCGIFFLAGS warp_tun_l3: %s", strerror(errno));
	ifr.ifr_flags |= IFF_UP | IFF_RUNNING;
	if (ioctl(ctl_s, SIOCSIFFLAGS, &ifr) < 0)
		die("SIOCSIFFLAGS warp_tun_l3: %s", strerror(errno));
	close(ctl_s);

	if (write_file_str(WARP_UNDERLAY_PATH, "enable warp_tun_l3\n") < 0)
		die("enable warp_tun_l3 failed");

	raw_s = socket(AF_INET, SOCK_RAW, IPPROTO_RAW);
	if (raw_s < 0)
		die("raw_s for tun spoof: %s", strerror(errno));
	if (setsockopt(raw_s, IPPROTO_IP, IP_HDRINCL, &one, sizeof(one)) < 0)
		die("IP_HDRINCL: %s", strerror(errno));
	if (setsockopt(raw_s, SOL_SOCKET, SO_BINDTODEVICE, "warp_tun_l3", 12) < 0)
		die("SO_BINDTODEVICE warp_tun_l3: %s", strerror(errno));

	/*
	 * Craft IPv4 packet on non-Ethernet L3 TUN with source 8.6.0.1
	 * (bytes 12..13 == 0x0806 == ETH_P_ARP) and 136.142.0.1
	 * (bytes 12..13 == 0x888E == ETH_P_PAE). Both must be dropped.
	 */
	const char *spoof_srcs[2] = { "8.6.0.1", "136.142.0.1" };
	for (int i = 0; i < 2; i++) {
		drop_before = read_underlay_counter("dropped_packets");
		dev_drop_before = read_netdev_tx_dropped("warp_tun_l3");

		memset(pkt, 0, sizeof(pkt));
		iph->version = 4;
		iph->ihl = 5;
		iph->ttl = 64;
		iph->protocol = IPPROTO_UDP;
		iph->tot_len = htons(sizeof(*iph) + sizeof(*uh) + 8);
		inet_pton(AF_INET, spoof_srcs[i], &iph->saddr);
		inet_pton(AF_INET, "10.88.0.2", &iph->daddr);
		iph->check = ip_checksum(iph, sizeof(*iph));
		uh->source = htons(41234);
		uh->dest = htons(UNDERLAY_BAD_PORT);
		uh->len = htons(sizeof(*uh) + 8);
		memcpy(pkt + sizeof(*iph) + sizeof(*uh), "SPOOFARP", 8);

		memset(&sin, 0, sizeof(sin));
		sin.sin_family = AF_INET;
		inet_pton(AF_INET, "10.88.0.2", &sin.sin_addr);
		if (sendto(raw_s, pkt, sizeof(*iph) + sizeof(*uh) + 8, 0,
			   (struct sockaddr *)&sin, sizeof(sin)) < 0)
			die("tun spoof sendto(%s): %s", spoof_srcs[i],
			    strerror(errno));

		pfd.fd = tun_fd;
		pfd.events = POLLIN;
		if (poll(&pfd, 1, 100) > 0) {
			uint8_t rbuf[128];
			ssize_t rn = read(tun_fd, rbuf, sizeof(rbuf));
			if (rn > 0 && memmem(rbuf, (size_t)rn, "SPOOFARP", 8))
				die("non-Ethernet L3 spoof %s leaked as ARP/EAPOL",
				    spoof_srcs[i]);
		}
		if (read_underlay_counter("dropped_packets") <= drop_before ||
		    read_netdev_tx_dropped("warp_tun_l3") <= dev_drop_before)
			die("tun spoof %s drop counters did not advance",
			    spoof_srcs[i]);
	}

	close(raw_s);
	if (write_file_str(WARP_UNDERLAY_PATH, "disable warp_tun_l3\n") < 0)
		die("disable warp_tun_l3 failed");
	close(tun_fd);
	printf("ok warp f03-non-eth-spoof arp_8_6_0_1=dropped eapol_136_142_0_1=dropped\n");
}

static void run_underlay_allowlist_test(const char *warp_ns_path,
					const char *isp_ns_path,
					const char *phy_dev,
					const char *isp_dev,
					const char *fwd_ns_path)
{
	int init_ns_fd = open_ns("/proc/self/ns/net");
	int warp_ns_fd = open_ns(warp_ns_path);
	int isp_ns_fd = open_ns(isp_ns_path);
	int fwd_ns_fd = fwd_ns_path ? open_ns(fwd_ns_path) : -1;
	uint8_t phy_mac[6], isp_mac[6], bcast_mac[6];
	uint8_t frame[256], vframe[260];
	int phy_idx = get_ifindex_and_mac(phy_dev, phy_mac);
	int sniffer = open_sniffer_in_ns(isp_ns_fd, init_ns_fd, isp_dev, isp_mac);
	char cmd[128];
	size_t flen, vlen;
	long long drop_before, dev_drop_before, allow_before;
	int reg_s, unreg_s, move_rc;

	memset(bcast_mac, 0xff, sizeof(bcast_mac));

	/* Configure allowlist on phy_dev from init_net with CAP_NET_ADMIN. */
	if (write_file_str(WARP_UNDERLAY_PATH, "clear_udp\n") < 0)
		die("underlay clear_udp failed");

	/* Wildcard UDP rules must be rejected with EINVAL (F-03). */
	if (write_file_str(WARP_UNDERLAY_PATH, "add_udp 0.0.0.0 51820\n") != -EINVAL)
		die("wildcard IPv4 add_udp was not rejected");
	if (write_file_str(WARP_UNDERLAY_PATH, "add_udp :: 51820\n") != -EINVAL)
		die("wildcard IPv6 add_udp was not rejected");

	snprintf(cmd, sizeof(cmd), "add_udp %s %u\n",
		 UNDERLAY_PEER_IP4, UNDERLAY_WG_PORT);
	if (write_file_str(WARP_UNDERLAY_PATH, cmd) < 0)
		die("add_udp v4 failed");

	snprintf(cmd, sizeof(cmd), "add_udp %s %u\n",
		 UNDERLAY_PEER_IP6, UNDERLAY_WG_PORT);
	if (write_file_str(WARP_UNDERLAY_PATH, cmd) < 0)
		die("add_udp v6 failed");

	snprintf(cmd, sizeof(cmd), "enable %s\n", phy_dev);
	if (write_file_str(WARP_UNDERLAY_PATH, cmd) < 0)
		die("enable %s failed", phy_dev);

	/* F-03: marked underlay NIC cannot be moved to another netns */
	move_rc = try_move_dev_netns(phy_dev, warp_ns_fd);
	if (move_rc != -EPERM)
		die("moving marked underlay NIC did not fail with -EPERM (rc=%d)",
		    move_rc);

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

	/* 11. Allowlisted ARP (0x0806, full 28-byte payload) */
	flen = build_simple_l2_frame(frame, phy_mac, bcast_mac, ETH_P_ARP,
				     "ALLOW-ARP-FRAME-000000000000");
	check_tx_allow(sniffer, "arp", ETH_P_ARP, "ALLOW-ARP-FRAME",
		       phy_idx, frame, flen);

	/* 12. Allowlisted EAPOL / 802.1X (0x888E) valid passes, bogus and trailing garbage drop */
	flen = build_eapol_frame(frame, phy_mac, isp_mac, 2, 1,
				 "ALLOW-EAPOL-8021X");
	check_tx_allow(sniffer, "eapol", ETH_P_PAE, "ALLOW-EAPOL-8021X",
		       phy_idx, frame, flen);

	flen = build_eapol_frame(frame, phy_mac, isp_mac, 0xff, 0xff,
				 "DROP-BOGUS-EAPOL");
	check_tx_drop(sniffer, phy_dev, "bogus-eapol", ETH_P_PAE,
		      "DROP-BOGUS-EAPOL", phy_idx, frame, flen, false);

	flen = build_eapol_frame(frame, phy_mac, isp_mac, 2, 1, "BODY");
	memcpy(frame + flen, "TRAILING-GARBAGE", 16);
	flen += 16;
	check_tx_drop(sniffer, phy_dev, "eapol-trailing-garbage", ETH_P_PAE,
		      "TRAILING-GARBAGE", phy_idx, frame, flen, false);

	/* 13. Allowlisted ICMPv6 Neighbor Solicitation (type 135) */
	flen = build_ipv6_icmp_frame(frame, phy_mac, isp_mac,
				     UNDERLAY_LOCAL_IP6, UNDERLAY_PEER_IP6,
				     135, "ALLOW-ICMP6-NS");
	check_tx_allow(sniffer, "icmp6-nd", ETH_P_IPV6, "ALLOW-ICMP6-NS",
		       phy_idx, frame, flen);

	/* 14. F-07: Single 802.1Q VLAN allowlisted UDP passes, VLAN TCP drops */
	flen = build_ipv4_udp_frame(frame, phy_mac, isp_mac,
				    UNDERLAY_LOCAL_IP4, UNDERLAY_PEER_IP4,
				    UNDERLAY_WG_PORT, UNDERLAY_WG_PORT,
				    "ALLOW-VLAN-UDP4");
	vlen = wrap_vlan_8021q(vframe, frame, flen, 42);
	check_tx_allow(sniffer, "vlan-wg-udp4", 0, "ALLOW-VLAN-UDP4",
		       phy_idx, vframe, vlen);

	flen = build_ipv4_tcp_frame(frame, phy_mac, isp_mac,
				    UNDERLAY_LOCAL_IP4, UNDERLAY_PEER_IP4,
				    40002, 443, "DROP-VLAN-TCP");
	vlen = wrap_vlan_8021q(vframe, frame, flen, 42);
	check_tx_drop(sniffer, phy_dev, "vlan-tcp-443", 0,
		      "DROP-VLAN-TCP", phy_idx, vframe, vlen, false);

	/* 15. F-07: IPv6 DestOpts allowlisted UDP passes, IPv6 Fragment drops */
	flen = build_ipv6_destopts_udp_frame(frame, phy_mac, isp_mac,
					     UNDERLAY_LOCAL_IP6,
					     UNDERLAY_PEER_IP6,
					     UNDERLAY_WG_PORT, UNDERLAY_WG_PORT,
					     "ALLOW-IP6-DESTOPTS");
	check_tx_allow(sniffer, "ipv6-destopts-udp", ETH_P_IPV6,
		       "ALLOW-IP6-DESTOPTS", phy_idx, frame, flen);

	flen = build_ipv6_frag_udp_frame(frame, phy_mac, isp_mac,
					 UNDERLAY_LOCAL_IP6, UNDERLAY_PEER_IP6,
					 UNDERLAY_WG_PORT, UNDERLAY_WG_PORT,
					 "DROP-IP6-FRAG");
	check_tx_drop(sniffer, phy_dev, "ipv6-frag-udp", ETH_P_IPV6,
		      "DROP-IP6-FRAG", phy_idx, frame, flen, false);

	flen = build_ipv6_routing_udp_frame(frame, phy_mac, isp_mac,
					    UNDERLAY_LOCAL_IP6,
					    UNDERLAY_PEER_IP6,
					    UNDERLAY_WG_PORT, UNDERLAY_WG_PORT,
					    "DROP-IP6-RTHDR");
	check_tx_drop(sniffer, phy_dev, "ipv6-routing-hdr-udp", ETH_P_IPV6,
		      "DROP-IP6-RTHDR", phy_idx, frame, flen, false);

	/* 16. F-03: Non-Ethernet L3 TUN 8.6.0.1 ARP spoof must drop */
	run_tun_arp_spoof_test();

	/* 17. F-03 & F-04: A_U registered socket set (skb->sk) verification */
	reg_s = socket(AF_INET, SOCK_DGRAM, 0);
	unreg_s = socket(AF_INET, SOCK_DGRAM, 0);
	if (reg_s < 0 || unreg_s < 0)
		die("A_U test sockets failed: %s", strerror(errno));

	snprintf(cmd, sizeof(cmd), "reg_sock %d\n", reg_s);
	if (write_file_str(WARP_UNDERLAY_PATH, cmd) < 0)
		die("reg_sock %d failed", reg_s);
	if (read_underlay_counter("registered_socks") < 1)
		die("registered_socks counter did not increment");

	/* Unregistered socket targeting allowlisted WG endpoint MUST drop */
	drop_before = read_underlay_counter("dropped_packets");
	dev_drop_before = read_netdev_tx_dropped(phy_dev);
	drain_sniffer(sniffer);
	send_inet_udp4_sock(unreg_s, UNDERLAY_PEER_IP4, UNDERLAY_WG_PORT,
			    "DROP-UNREG-SOCK");
	if (sniffer_wait_tag(sniffer, ETH_P_IP,
			     (const uint8_t *)"DROP-UNREG-SOCK", 15, 150))
		die("unregistered socket leaked past A_U skb->sk check");
	if (read_underlay_counter("dropped_packets") <= drop_before ||
	    read_netdev_tx_dropped(phy_dev) <= dev_drop_before)
		die("drop counters did not increment on unregistered socket");

	/* Registered A_U socket targeting allowlisted WG endpoint MUST pass */
	allow_before = read_underlay_counter("allowed_packets");
	drain_sniffer(sniffer);
	send_inet_udp4_sock(reg_s, UNDERLAY_PEER_IP4, UNDERLAY_WG_PORT,
			    "ALLOW-AU-SOCK");
	if (!sniffer_wait_tag(sniffer, ETH_P_IP,
			      (const uint8_t *)"ALLOW-AU-SOCK", 13, 1500))
		die("registered A_U socket was dropped");
	if (read_underlay_counter("allowed_packets") <= allow_before)
		die("allowed_packets did not increment on registered A_U socket");

	printf("ok warp underlay-allowlist dropped=%lld allowed=%lld dev_tx_dropped=%lld netns_move=EPERM vlan=pass ip6_ext=pass ip6_frag=drop ip6_rthdr=drop eapol_bounded=pass au_sock=enforced\n",
	       read_underlay_counter("dropped_packets"),
	       read_underlay_counter("allowed_packets"),
	       read_netdev_tx_dropped(phy_dev));

	/* 18. F-04 & F-10: U underlay token, W target, irreversible global_seal */
	{
		int p_u_ready[2], p_go[2], p_w_ready[2], u_status = 0;
		pid_t u_pid, w_target_pid;
		char ch_sync = 0;

		if (pipe(p_u_ready) < 0 || pipe(p_go) < 0 || pipe(p_w_ready) < 0)
			die("pipe for U/W global_seal test: %s", strerror(errno));

		/* Spawn a live sealed W task so U confinement tests ptrace/proc-mem against W */
		w_target_pid = fork();
		if (w_target_pid < 0)
			die("fork sealed W target: %s", strerror(errno));
		if (w_target_pid == 0) {
			close(p_u_ready[0]);
			close(p_u_ready[1]);
			close(p_go[0]);
			close(p_go[1]);
			close(p_w_ready[0]);
			if (setns(warp_ns_fd, CLONE_NEWNET) < 0)
				die("w_target setns(warp): %s", strerror(errno));
			if (write_file_str(WARP_SEAL_PATH, "seal\n") < 0)
				die("w_target seal failed");
			if (write(p_w_ready[1], "W", 1) != 1)
				die("w_target ready write failed");
			close(p_w_ready[1]);
			for (;;)
				pause();
		}
		close(p_w_ready[1]);
		if (read(p_w_ready[0], &ch_sync, 1) != 1 || ch_sync != 'W')
			die("sealed W target failed to initialize");
		close(p_w_ready[0]);

		u_pid = fork();
		if (u_pid < 0)
			die("fork U role child: %s", strerror(errno));
		if (u_pid == 0) {
			char sbuf[128], w_mem[64];
			char dummy_mod[16] = { 0 };
			char *const argv_true[] = { "/bin/true", NULL };
			int nl, fid;

			close(p_u_ready[0]);
			close(p_go[1]);
			if (write_file_str(WARP_SEAL_PATH, "underlay\n") < 0)
				die("U role transition failed");
			if (read_file_str(WARP_SEAL_PATH, sbuf, sizeof(sbuf)) < 0 ||
			    strncmp(sbuf, "underlay global=0", 17) != 0)
				die("unexpected U status before global_seal: %s",
				    sbuf);
			if (write(p_u_ready[1], "U", 1) != 1)
				die("U ready write failed");
			if (read(p_go[0], &ch_sync, 1) != 1 || ch_sync != 'S')
				die("U wait for global_seal failed");

			/* F-10: After global_seal, U may GET/STATUS portal but NOT SUBMIT */
			nl = socket(AF_NETLINK, SOCK_RAW, NETLINK_GENERIC);
			if (nl < 0)
				die("U genl socket: %s", strerror(errno));
			fid = resolve_warp_genl_id(nl);
			if (fid <= 0)
				die("U genl resolve warp failed: %d", fid);
			if (send_warp_portal_cmd(nl, (uint16_t)fid, 1, NULL) < 0)
				die("U WARP_PORTAL_GET failed: %s",
				    strerror(errno));
			if (send_warp_portal_cmd(nl, (uint16_t)fid, 3, NULL) < 0)
				die("U WARP_PORTAL_STATUS failed: %s",
				    strerror(errno));
			EXPECT_DENIED("U WARP_PORTAL_SUBMIT",
				      send_warp_portal_cmd(nl, (uint16_t)fid,
							   2, "spoof=u"));
			close(nl);

			/* F-04: After global_seal, U is confined against exec/ptrace/setns/mount/mod/proc-mem */
			EXPECT_DENIED("U execve after global_seal",
				      execve("/bin/true", argv_true, NULL));
			EXPECT_DENIED("U ptrace(W) after global_seal",
				      ptrace(PTRACE_ATTACH, w_target_pid, 0, 0));
			EXPECT_DENIED("U setns(W) after global_seal",
				      setns(warp_ns_fd, CLONE_NEWNET));
			EXPECT_DENIED("U mount after global_seal",
				      mount("tmpfs", "/tmp", "tmpfs", 0, NULL));
			EXPECT_DENIED("U init_module after global_seal",
				      syscall(SYS_init_module, dummy_mod,
					      sizeof(dummy_mod), ""));
			snprintf(w_mem, sizeof(w_mem), "/proc/%d/mem",
				 (int)w_target_pid);
			expect_open_denied(w_mem);
			_exit(0);
		}
		close(p_u_ready[1]);
		close(p_go[0]);
		if (read(p_u_ready[0], &ch_sync, 1) != 1 || ch_sync != 'U')
			die("U child failed to enter underlay role");
		close(p_u_ready[0]);

		/* Pre-global_seal: configure real kernel WireGuard devs and register port 51820 */
		configure_wg_device("warp_wg_ok", 0x11, 0x22,
				    UNDERLAY_WG_PORT,
				    UNDERLAY_PEER_IP4, UNDERLAY_WG_PORT);
		configure_wg_device("warp_wg_bad", 0x33, 0x44,
				    UNDERLAY_WG_UNREG_PORT,
				    UNDERLAY_PEER_IP4, UNDERLAY_WG_PORT);
		snprintf(cmd, sizeof(cmd), "reg_kern_udp %u\n",
			 UNDERLAY_WG_PORT);
		if (write_file_str(WARP_UNDERLAY_PATH, cmd) < 0)
			die("reg_kern_udp %u failed", UNDERLAY_WG_PORT);

		/* Trigger one-way atomic global_seal */
		if (write_file_str(WARP_SEAL_PATH, "global_seal\n") < 0)
			die("global_seal failed");

		/* Underlay allowlist, rules, socket registry, BPF, SQPOLL frozen */
		snprintf(cmd, sizeof(cmd), "disable %s\n", phy_dev);
		if (write_file_str(WARP_UNDERLAY_PATH, cmd) != -EPERM)
			die("disable phy_dev succeeded after global_seal");
		if (write_file_str(WARP_UNDERLAY_PATH, "clear_udp\n") != -EPERM)
			die("clear_udp succeeded after global_seal");
		snprintf(cmd, sizeof(cmd), "reg_sock %d\n", unreg_s);
		if (write_file_str(WARP_UNDERLAY_PATH, cmd) != -EPERM)
			die("reg_sock succeeded after global_seal");
		snprintf(cmd, sizeof(cmd), "reg_kern_udp %u\n",
			 UNDERLAY_WG_UNREG_PORT);
		if (write_file_str(WARP_UNDERLAY_PATH, cmd) != -EPERM)
			die("reg_kern_udp succeeded after global_seal");
		if (write_file_str(WARP_SEAL_PATH, "global_seal\n") != -EPERM)
			die("re-global_seal did not fail with EPERM");
		EXPECT_DENIED("post-global-seal host bpf(BPF_MAP_CREATE)",
			      try_bpf_map_create());
		EXPECT_DENIED("post-global-seal host io_uring SQPOLL",
			      try_sqpoll_setup());

		/* F-10: After global_seal, unsealed/unset host uid 0 CANNOT call portal genl */
		{
			int nl = socket(AF_NETLINK, SOCK_RAW, NETLINK_GENERIC);
			int fid;

			if (nl < 0)
				die("post-seal host genl socket: %s",
				    strerror(errno));
			fid = resolve_warp_genl_id(nl);
			if (fid <= 0)
				die("post-seal host genl resolve warp: %d", fid);
			EXPECT_DENIED("post-global-seal unset root WARP_PORTAL_GET",
				      send_warp_portal_cmd(nl, (uint16_t)fid,
							   1, NULL));
			EXPECT_DENIED("post-global-seal unset root WARP_PORTAL_SUBMIT",
				      send_warp_portal_cmd(nl, (uint16_t)fid,
							   2, "spoof=root"));
			EXPECT_DENIED("post-global-seal unset root WARP_PORTAL_STATUS",
				      send_warp_portal_cmd(nl, (uint16_t)fid,
							   3, NULL));
			close(nl);
		}

		/* Signal U child to run post-global_seal confinement & portal checks */
		if (write(p_go[1], "S", 1) != 1)
			die("signal U child failed");
		close(p_go[1]);
		if (waitpid(u_pid, &u_status, 0) < 0 ||
		    !WIFEXITED(u_status) || WEXITSTATUS(u_status) != 0)
			die("U role child failed after global_seal (status=%d)",
			    u_status);
		stop_child(w_target_pid);

		/* Registered A_U socket still transmits after global_seal; unreg drops */
		drain_sniffer(sniffer);
		send_inet_udp4_sock(reg_s, UNDERLAY_PEER_IP4, UNDERLAY_WG_PORT,
				    "ALLOW-POST-GSEAL");
		if (!sniffer_wait_tag(sniffer, ETH_P_IP,
				      (const uint8_t *)"ALLOW-POST-GSEAL",
				      16, 1500))
			die("registered A_U socket failed after global_seal");

		drop_before = read_underlay_counter("dropped_packets");
		drain_sniffer(sniffer);
		send_inet_udp4_sock(unreg_s, UNDERLAY_PEER_IP4, UNDERLAY_WG_PORT,
				    "DROP-POST-GSEAL");
		if (sniffer_wait_tag(sniffer, ETH_P_IP,
				     (const uint8_t *)"DROP-POST-GSEAL",
				     15, 150) ||
		    read_underlay_counter("dropped_packets") <= drop_before)
			die("unregistered socket was not dropped after global_seal");

		printf("ok warp global-seal disable=EPERM reg_sock=EPERM reg_kern_udp=EPERM u_exec=EPERM u_ptrace_w=EPERM u_setns=EPERM u_mount=EPERM u_mod=EPERM u_portal=scoped unset_root_portal=EPERM host_bpf=EPERM host_sqpoll=EPERM au_tx=pass\n");

		/*
		 * 19. Real kernel WireGuard (skb->sk == NULL, skb_iif == 0)
		 * and IP-forwarded spoof (skb->sk == NULL, skb_iif != 0)
		 */
		allow_before = read_underlay_counter("allowed_packets");
		drain_sniffer(sniffer);
		send_inet_udp4("10.99.1.2", 1234, "WG-OK-TRIGGER");
		if (!sniffer_wait_udp4(sniffer, UNDERLAY_PEER_IP4,
				       UNDERLAY_WG_PORT, UNDERLAY_WG_PORT,
				       2000))
			die("real kernel WireGuard registered port %u did not transmit",
			    UNDERLAY_WG_PORT);
		if (read_underlay_counter("allowed_packets") <= allow_before)
			die("allowed_packets did not advance for real WireGuard");

		drop_before = read_underlay_counter("dropped_packets");
		dev_drop_before = read_netdev_tx_dropped(phy_dev);
		drain_sniffer(sniffer);
		send_inet_udp4("10.99.2.2", 1234, "WG-BAD-TRIGGER");
		if (sniffer_wait_udp4(sniffer, UNDERLAY_PEER_IP4,
				      UNDERLAY_WG_UNREG_PORT, UNDERLAY_WG_PORT,
				      300))
			die("unregistered kernel WireGuard port %u leaked",
			    UNDERLAY_WG_UNREG_PORT);
		for (int i = 0; i < 20; i++) {
			if (read_underlay_counter("dropped_packets") > drop_before &&
			    read_netdev_tx_dropped(phy_dev) > dev_drop_before)
				break;
			if (sniffer_wait_udp4(sniffer, UNDERLAY_PEER_IP4,
					      UNDERLAY_WG_UNREG_PORT,
					      UNDERLAY_WG_PORT, 50))
				die("unregistered kernel WireGuard port %u leaked late",
				    UNDERLAY_WG_UNREG_PORT);
		}
		if (read_underlay_counter("dropped_packets") <= drop_before ||
		    read_netdev_tx_dropped(phy_dev) <= dev_drop_before)
			die("drop counters did not advance for unregistered WireGuard port %u",
			    UNDERLAY_WG_UNREG_PORT);

		if (fwd_ns_fd < 0)
			die("missing fwd_ns for skb_iif != 0 forwarding check");
		drop_before = read_underlay_counter("dropped_packets");
		dev_drop_before = read_netdev_tx_dropped(phy_dev);
		drain_sniffer(sniffer);
		{
			struct sockaddr_in bind_addr;
			int fwd_s;

			if (setns(fwd_ns_fd, CLONE_NEWNET) < 0)
				die("setns(fwd): %s", strerror(errno));
			fwd_s = socket(AF_INET, SOCK_DGRAM, 0);
			if (fwd_s < 0)
				die("fwd socket: %s", strerror(errno));
			memset(&bind_addr, 0, sizeof(bind_addr));
			bind_addr.sin_family = AF_INET;
			bind_addr.sin_port = htons(UNDERLAY_WG_PORT);
			bind_addr.sin_addr.s_addr = htonl(INADDR_ANY);
			if (bind(fwd_s, (struct sockaddr *)&bind_addr,
				 sizeof(bind_addr)) < 0)
				die("fwd bind(%u): %s", UNDERLAY_WG_PORT,
				    strerror(errno));
			send_inet_udp4_sock(fwd_s, UNDERLAY_PEER_IP4,
					    UNDERLAY_WG_PORT, "DROP-FWD-WG");
			close(fwd_s);
			if (setns(init_ns_fd, CLONE_NEWNET) < 0)
				die("restore init_net after fwd: %s",
				    strerror(errno));
		}
		if (sniffer_wait_tag(sniffer, ETH_P_IP,
				     (const uint8_t *)"DROP-FWD-WG", 11, 200))
			die("forwarded skb_iif != 0 UDP with registered sport leaked");
		if (read_underlay_counter("dropped_packets") <= drop_before ||
		    read_netdev_tx_dropped(phy_dev) <= dev_drop_before)
			die("drop counters did not advance for forwarded skb_iif != 0 UDP");

		printf("ok warp wg-kernel-udp reg_wg_51820=pass unreg_wg_51821=drop fwd_skb_iif=drop eapol_trailing=drop\n");
	}

	close(reg_s);
	close(unreg_s);
	close(sniffer);
	if (fwd_ns_fd >= 0)
		close(fwd_ns_fd);
	close(warp_ns_fd);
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

	if (argc != 6 && argc != 7)
		die("usage: warp-lsm-test <warp_ns> <isp_ns> <phy_dev> <isp_dev> <tun_dev> [fwd_ns]");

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
	run_underlay_allowlist_test(argv[1], argv[2], argv[3], argv[4],
				    argc == 7 ? argv[6] : NULL);

	return 0;
}
