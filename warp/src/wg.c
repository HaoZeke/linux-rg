#include "warp.h"

#include <arpa/inet.h>
#include <errno.h>
#include <linux/netlink.h>
#include <linux/wireguard.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static int split_host_port(const char *endpoint, char *host, size_t hostlen,
			   unsigned *port)
{
	const char *colon;
	char *end = NULL;
	unsigned long value;

	colon = strrchr(endpoint, ':');
	if (!colon || colon == endpoint || colon[1] == '\0')
		return -EINVAL;
	if ((size_t)(colon - endpoint) >= hostlen)
		return -EINVAL;
	memcpy(host, endpoint, (size_t)(colon - endpoint));
	host[colon - endpoint] = '\0';
	errno = 0;
	value = strtoul(colon + 1, &end, 10);
	if (errno || end == colon + 1 || !end || *end || value == 0 || value > 65535)
		return -EINVAL;
	*port = (unsigned)value;
	return 0;
}

static int split_cidr(const char *cidr, struct in_addr *addr, unsigned *prefix)
{
	char copy[64];
	char *slash;
	char *end = NULL;
	unsigned long value;

	if (strlen(cidr) >= sizeof(copy))
		return -EINVAL;
	memcpy(copy, cidr, strlen(cidr) + 1);
	slash = strchr(copy, '/');
	if (!slash || slash[1] == '\0')
		return -EINVAL;
	*slash = '\0';
	errno = 0;
	value = strtoul(slash + 1, &end, 10);
	if (errno || end == slash + 1 || !end || *end || value > 32)
		return -EINVAL;
	if (inet_pton(AF_INET, copy, addr) != 1)
		return -EINVAL;
	*prefix = (unsigned)value;
	return 0;
}

int wg_set_device(const char *ifname, const unsigned char priv[32],
		  unsigned port, const unsigned char peer[32],
		  const char *endpoint, const char *allowed)
{
	struct nb nb;
	struct sockaddr_in sa;
	struct in_addr ip;
	unsigned eport, prefix;
	char host[64];
	uint16_t listen, family, cidr;
	uint32_t flags, pflags;
	size_t peers, one, ips, oneip;
	unsigned char rx[4096];
	size_t rxlen = 0;
	int fd, family_id_rc, rc;
	uint32_t family_id;

	if (port == 0 || port > 65535)
		return -EINVAL;
	if (split_host_port(endpoint, host, sizeof(host), &eport))
		return -EINVAL;
	if (split_cidr(allowed, &ip, &prefix))
		return -EINVAL;
	memset(&sa, 0, sizeof(sa));
	sa.sin_family = AF_INET;
	sa.sin_port = htons((uint16_t)eport);
	if (inet_pton(AF_INET, host, &sa.sin_addr) != 1)
		return -EINVAL;

	fd = genl_open();
	if (fd < 0)
		return fd;
	family_id_rc = genl_resolve(fd, WG_GENL_NAME, &family_id);
	if (family_id_rc < 0) {
		rc = family_id_rc;
		goto out;
	}

	nb_init(&nb);
	nb_attr_str(&nb, WGDEVICE_A_IFNAME, ifname);
	nb_attr(&nb, WGDEVICE_A_PRIVATE_KEY, priv, WG_KEY_LEN);
	listen = (uint16_t)port;
	nb_attr_u16(&nb, WGDEVICE_A_LISTEN_PORT, listen);
	flags = WGDEVICE_F_REPLACE_PEERS;
	nb_attr_u32(&nb, WGDEVICE_A_FLAGS, flags);

	peers = nb_nest(&nb, WGDEVICE_A_PEERS);
	one = nb_nest(&nb, 0);
	nb_attr(&nb, WGPEER_A_PUBLIC_KEY, peer, WG_KEY_LEN);
	pflags = WGPEER_F_REPLACE_ALLOWEDIPS;
	nb_attr_u32(&nb, WGPEER_A_FLAGS, pflags);
	nb_attr(&nb, WGPEER_A_ENDPOINT, &sa, sizeof(sa));
	ips = nb_nest(&nb, WGPEER_A_ALLOWEDIPS);
	oneip = nb_nest(&nb, 0);
	family = AF_INET;
	nb_attr_u16(&nb, WGALLOWEDIP_A_FAMILY, family);
	nb_attr(&nb, WGALLOWEDIP_A_IPADDR, &ip, sizeof(ip));
	cidr = (uint16_t)prefix;
	nb_attr_u8(&nb, WGALLOWEDIP_A_CIDR_MASK, (uint8_t)cidr);
	nb_nest_end(&nb, oneip);
	nb_nest_end(&nb, ips);
	nb_nest_end(&nb, one);
	nb_nest_end(&nb, peers);

	rc = genl_call(fd, family_id, WG_CMD_SET_DEVICE, WG_GENL_VERSION,
		       NLM_F_ACK, &nb, rx, sizeof(rx), &rxlen);
	nb_free(&nb);
out:
	close(fd);
	return rc;
}

int wg_public_key(const char *ifname, unsigned char pub[32])
{
	struct nb nb;
	unsigned char rx[8192];
	size_t rxlen = 0;
	const unsigned char *data;
	uint16_t dlen;
	int fd, rc;
	uint32_t family_id;

	fd = genl_open();
	if (fd < 0)
		return fd;
	rc = genl_resolve(fd, WG_GENL_NAME, &family_id);
	if (rc < 0)
		goto out;
	nb_init(&nb);
	nb_attr_str(&nb, WGDEVICE_A_IFNAME, ifname);
	rc = genl_call(fd, family_id, WG_CMD_GET_DEVICE, WG_GENL_VERSION,
		       NLM_F_DUMP, &nb, rx, sizeof(rx), &rxlen);
	nb_free(&nb);
	if (rc < 0)
		goto out;
	if (!genl_attr(rx, rxlen, WGDEVICE_A_PUBLIC_KEY, &data, &dlen) ||
	    dlen != WG_KEY_LEN) {
		rc = -ENOENT;
		goto out;
	}
	memcpy(pub, data, WG_KEY_LEN);
	rc = 0;
out:
	close(fd);
	return rc;
}
