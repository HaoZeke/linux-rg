#include "warp.h"

#include <errno.h>
#include <linux/genetlink.h>
#include <linux/netlink.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

void nb_init(struct nb *n)
{
	n->cap = 4096;
	n->len = 0;
	n->b = xmalloc(n->cap);
}

void nb_free(struct nb *n)
{
	if (n->b && n->cap)
		explicit_bzero(n->b, n->cap);
	free(n->b);
	n->b = NULL;
	n->len = 0;
	n->cap = 0;
}

static void nb_need(struct nb *n, size_t more)
{
	if (more > SIZE_MAX - n->len)
		die("netlink message is too large");
	while (n->len + more > n->cap) {
		unsigned char *grown;

		if (n->cap > SIZE_MAX / 2)
			die("netlink message is too large");
		n->cap *= 2;
		grown = realloc(n->b, n->cap);
		if (!grown)
			die("out of memory");
		n->b = grown;
	}
}

static void nb_align(struct nb *n)
{
	size_t aligned = (n->len + 3u) & ~3u;

	nb_need(n, aligned - n->len);
	memset(n->b + n->len, 0, aligned - n->len);
	n->len = aligned;
}

void nb_attr(struct nb *n, uint16_t type, const void *data, size_t len)
{
	struct nlattr hdr;

	if (len > 65531)
		die("attribute too large");
	hdr.nla_len = (uint16_t)(sizeof(hdr) + len);
	hdr.nla_type = type;
	nb_need(n, sizeof(hdr) + len + 3);
	memcpy(n->b + n->len, &hdr, sizeof(hdr));
	n->len += sizeof(hdr);
	if (len && data)
		memcpy(n->b + n->len, data, len);
	n->len += len;
	nb_align(n);
}

void nb_attr_u8(struct nb *n, uint16_t type, uint8_t value)
{
	nb_attr(n, type, &value, sizeof(value));
}

void nb_attr_u16(struct nb *n, uint16_t type, uint16_t value)
{
	nb_attr(n, type, &value, sizeof(value));
}

void nb_attr_u32(struct nb *n, uint16_t type, uint32_t value)
{
	nb_attr(n, type, &value, sizeof(value));
}

void nb_attr_str(struct nb *n, uint16_t type, const char *text)
{
	nb_attr(n, type, text, strlen(text) + 1);
}

size_t nb_nest(struct nb *n, uint16_t type)
{
	struct nlattr hdr;
	size_t at;

	at = n->len;
	hdr.nla_len = sizeof(hdr);
	hdr.nla_type = (uint16_t)(type | NLA_F_NESTED);
	nb_need(n, sizeof(hdr));
	memcpy(n->b + n->len, &hdr, sizeof(hdr));
	n->len += sizeof(hdr);
	return at;
}

void nb_nest_end(struct nb *n, size_t at)
{
	uint16_t len;

	if (n->len < at + sizeof(struct nlattr) || n->len - at > 65535)
		die("nested attribute length");
	len = (uint16_t)(n->len - at);
	memcpy(n->b + at, &len, sizeof(len));
}

int nla_next(struct nla_iter *it, uint16_t *type,
	     const unsigned char **data, uint16_t *dlen)
{
	uint16_t nlen, ntype;

	if (it->off + sizeof(struct nlattr) > it->len)
		return 0;
	memcpy(&nlen, it->base + it->off, sizeof(nlen));
	memcpy(&ntype, it->base + it->off + sizeof(nlen), sizeof(ntype));
	if (nlen < sizeof(struct nlattr) || it->off + nlen > it->len)
		return -1;
	*type = (uint16_t)(ntype & NLA_TYPE_MASK);
	*data = it->base + it->off + sizeof(struct nlattr);
	*dlen = (uint16_t)(nlen - sizeof(struct nlattr));
	it->off += (nlen + 3u) & ~3u;
	return 1;
}

int genl_open(void)
{
	struct sockaddr_nl sa;
	struct timeval tv;
	int fd;

	fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_GENERIC);
	if (fd < 0)
		return -errno;
	memset(&sa, 0, sizeof(sa));
	sa.nl_family = AF_NETLINK;
	if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
		int err = errno;

		close(fd);
		return -err;
	}
	tv.tv_sec = 3;
	tv.tv_usec = 0;
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	return fd;
}

static uint32_t genl_seq;

int genl_call(int fd, uint32_t family, uint8_t cmd, uint8_t version,
	      uint16_t flags, const struct nb *attrs,
	      unsigned char *rx, size_t rxcap, size_t *rxlen)
{
	unsigned char *msg;
	struct nlmsghdr *nl;
	struct genlmsghdr *gh;
	struct sockaddr_nl da;
	size_t alen = attrs ? attrs->len : 0;
	size_t mlen;
	size_t got = 0;
	uint32_t seq;
	int want_ack = (flags & NLM_F_ACK) != 0;
	int want_done = (flags & NLM_F_DUMP) != 0;
	int rc = 0;
	int ack = 0;
	int saw_done = 0;
	unsigned char pkt[8192];

	if (alen > SIZE_MAX - (NLMSG_HDRLEN + GENL_HDRLEN))
		return -E2BIG;
	mlen = NLMSG_HDRLEN + GENL_HDRLEN + alen;
	if (mlen > UINT32_MAX)
		return -E2BIG;
	msg = xmalloc(mlen);
	nl = (struct nlmsghdr *)msg;
	gh = (struct genlmsghdr *)(msg + NLMSG_HDRLEN);
	seq = ++genl_seq;
	nl->nlmsg_len = (uint32_t)mlen;
	nl->nlmsg_type = (uint16_t)family;
	nl->nlmsg_flags = (uint16_t)(NLM_F_REQUEST | flags);
	nl->nlmsg_seq = seq;
	nl->nlmsg_pid = 0;
	gh->cmd = cmd;
	gh->version = version;
	gh->reserved = 0;
	if (alen)
		memcpy(msg + NLMSG_HDRLEN + GENL_HDRLEN, attrs->b, alen);
	memset(&da, 0, sizeof(da));
	da.nl_family = AF_NETLINK;
	if (sendto(fd, msg, mlen, 0, (struct sockaddr *)&da, sizeof(da)) < 0) {
		rc = -errno;
		goto out;
	}

	for (;;) {
		struct sockaddr_nl src;
		socklen_t sl = sizeof(src);
		ssize_t n;
		size_t off = 0;

		memset(&src, 0, sizeof(src));
		n = recvfrom(fd, pkt, sizeof(pkt), MSG_TRUNC,
			     (struct sockaddr *)&src, &sl);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			rc = -errno;
			goto out;
		}
		if (n == 0) {
			rc = -EPIPE;
			goto out;
		}
		if (src.nl_family != AF_NETLINK || src.nl_pid != 0)
			continue;
		if ((size_t)n > sizeof(pkt)) {
			rc = -ENOBUFS;
			goto out;
		}
		while (off + sizeof(struct nlmsghdr) <= (size_t)n) {
			struct nlmsghdr nh;
			size_t aligned;

			memcpy(&nh, pkt + off, sizeof(nh));
			if (nh.nlmsg_len < sizeof(nh) ||
			    off + nh.nlmsg_len > (size_t)n) {
				rc = -EINVAL;
				goto out;
			}
			aligned = NLMSG_ALIGN(nh.nlmsg_len);
			if (aligned < nh.nlmsg_len) {
				rc = -EINVAL;
				goto out;
			}
			if (nh.nlmsg_seq != seq) {
				off += aligned;
				continue;
			}
			if (nh.nlmsg_type == NLMSG_ERROR) {
				int err = 0;

				if (nh.nlmsg_len >= sizeof(nh) + sizeof(err))
					memcpy(&err, pkt + off + sizeof(nh),
					       sizeof(err));
				if (err < 0) {
					rc = err;
					goto out;
				}
				ack = 1;
			} else if (nh.nlmsg_type == NLMSG_DONE) {
				int err = 0;

				if (nh.nlmsg_len >= sizeof(nh) + sizeof(err))
					memcpy(&err, pkt + off + sizeof(nh),
					       sizeof(err));
				if (err < 0) {
					rc = err;
					goto out;
				}
				want_done = 0;
				saw_done = 1;
			} else {
				if (aligned > rxcap - got) {
					rc = -ENOSPC;
					goto out;
				}
				memcpy(rx + got, pkt + off, nh.nlmsg_len);
				if (aligned > nh.nlmsg_len)
					memset(rx + got + nh.nlmsg_len, 0,
					       aligned - nh.nlmsg_len);
				got += aligned;
			}
			off += aligned;
		}
		if (ack || saw_done || (!want_ack && !want_done && got))
			break;
	}
	*rxlen = got;
out:
	explicit_bzero(msg, mlen);
	explicit_bzero(pkt, sizeof(pkt));
	free(msg);
	return rc;
}

int genl_resolve(int fd, const char *name, uint32_t *family)
{
	struct nb nb;
	unsigned char rx[8192];
	size_t rxlen = 0;
	struct nla_iter it;
	const unsigned char *data;
	uint16_t dlen, type;
	int rc, step;

	nb_init(&nb);
	nb_attr_str(&nb, CTRL_ATTR_FAMILY_NAME, name);
	rc = genl_call(fd, GENL_ID_CTRL, CTRL_CMD_GETFAMILY, 1, NLM_F_ACK,
		       &nb, rx, sizeof(rx), &rxlen);
	nb_free(&nb);
	if (rc < 0)
		return rc;
	it.base = rx;
	it.len = rxlen;
	it.off = 0;
	while (it.off + sizeof(struct nlmsghdr) <= rxlen) {
		struct nlmsghdr nh;
		size_t start, end;

		memcpy(&nh, rx + it.off, sizeof(nh));
		if (nh.nlmsg_len < sizeof(nh) || it.off + nh.nlmsg_len > rxlen)
			return -EINVAL;
		if (nh.nlmsg_type == NLMSG_ERROR || nh.nlmsg_type == NLMSG_DONE ||
		    nh.nlmsg_len < NLMSG_HDRLEN + GENL_HDRLEN) {
			it.off += NLMSG_ALIGN(nh.nlmsg_len);
			continue;
		}
		start = it.off + NLMSG_HDRLEN + GENL_HDRLEN;
		end = it.off + nh.nlmsg_len;
		it.off = start;
		it.len = end;
		while ((step = nla_next(&it, &type, &data, &dlen)) > 0) {
			if (type == CTRL_ATTR_FAMILY_ID && dlen == sizeof(uint16_t)) {
				uint16_t id;

				memcpy(&id, data, sizeof(id));
				*family = id;
				return 0;
			}
		}
		it.base = rx;
		it.len = rxlen;
		it.off = (end + 3u) & ~3u;
	}
	return -ENOENT;
}

int genl_attr(const unsigned char *rx, size_t rxlen, uint16_t want,
	      const unsigned char **data, uint16_t *dlen)
{
	size_t off = 0;

	while (off + sizeof(struct nlmsghdr) <= rxlen) {
		struct nlmsghdr nh;
		struct nla_iter it;
		uint16_t type;
		int step;

		memcpy(&nh, rx + off, sizeof(nh));
		if (nh.nlmsg_len < sizeof(nh) || off + nh.nlmsg_len > rxlen)
			break;
		if (nh.nlmsg_type != NLMSG_ERROR && nh.nlmsg_type != NLMSG_DONE &&
		    nh.nlmsg_len >= NLMSG_HDRLEN + GENL_HDRLEN) {
			it.base = rx;
			it.off = off + NLMSG_HDRLEN + GENL_HDRLEN;
			it.len = off + nh.nlmsg_len;
			while ((step = nla_next(&it, &type, data, dlen)) > 0) {
				if (type == want)
					return 1;
			}
		}
		off += NLMSG_ALIGN(nh.nlmsg_len);
	}
	return 0;
}
