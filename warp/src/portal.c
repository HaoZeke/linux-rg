#include "warp.h"

#include "../include/warp_uapi.h"

#include <errno.h>
#include <linux/genetlink.h>
#include <linux/netlink.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define WARP_FAMILY_PATH "/run/warp.family"

static int append(char *out, size_t cap, size_t *used, const char *line)
{
	size_t n = strlen(line);

	if (*used + n + 1 >= cap)
		return -ENOSPC;
	memcpy(out + *used, line, n);
	*used += n;
	out[*used] = '\0';
	return 0;
}

static int cstr_attr(const unsigned char *data, uint16_t dlen, size_t max,
		     char *dst, size_t cap)
{
	if (dlen == 0 || dlen > max || data[dlen - 1] != '\0')
		return -1;
	if (dlen > cap)
		return -1;
	memcpy(dst, data, dlen);
	return 0;
}

int portal_publish(int fd, uint32_t family, const char *origin)
{
	struct nb nb;
	unsigned char rx[4096];
	size_t rxlen = 0;
	int rc;

	nb_init(&nb);
	nb_attr_u32(&nb, WARP_ATTR_PORTAL_STATE, WARP_PORTAL_STATE_REQUIRED);
	nb_attr_str(&nb, WARP_ATTR_PORTAL_ORIGIN, origin);
	nb_attr_str(&nb, WARP_ATTR_PORTAL_FIELDS, "user token");
	rc = genl_call(fd, family, WARP_PORTAL_GET, WARP_GENL_VERSION,
		       NLM_F_ACK, &nb, rx, sizeof(rx), &rxlen);
	nb_free(&nb);
	if (rc < 0)
		return rc;

	nb_init(&nb);
	nb_attr_u8(&nb, WARP_ATTR_ASSOCIATED, 1);
	nb_attr_u8(&nb, WARP_ATTR_TUNNEL_UP, 1);
	rc = genl_call(fd, family, WARP_PORTAL_STATUS, WARP_GENL_VERSION,
		       NLM_F_ACK, &nb, rx, sizeof(rx), &rxlen);
	nb_free(&nb);
	return rc;
}

int portal_get(int fd, uint32_t family, char *out, size_t cap)
{
	struct nb nb;
	unsigned char rx[8192];
	size_t rxlen = 0, used = 0, off;
	int rc, saw_origin = 0;

	nb_init(&nb);
	rc = genl_call(fd, family, WARP_PORTAL_GET, WARP_GENL_VERSION,
		       NLM_F_ACK, &nb, rx, sizeof(rx), &rxlen);
	nb_free(&nb);
	if (rc < 0)
		return rc;
	out[0] = '\0';
	off = 0;
	while (off + sizeof(struct nlmsghdr) <= rxlen) {
		struct nlmsghdr nh;
		struct nla_iter it;
		const unsigned char *data;
		uint16_t type, dlen;
		int step;

		memcpy(&nh, rx + off, sizeof(nh));
		if (nh.nlmsg_len < sizeof(nh) || off + nh.nlmsg_len > rxlen)
			break;
		if (nh.nlmsg_type != NLMSG_ERROR && nh.nlmsg_type != NLMSG_DONE &&
		    nh.nlmsg_len >= NLMSG_HDRLEN + GENL_HDRLEN) {
			it.base = rx;
			it.off = off + NLMSG_HDRLEN + GENL_HDRLEN;
			it.len = off + nh.nlmsg_len;
			while ((step = nla_next(&it, &type, &data, &dlen)) > 0) {
				char text[WARP_PORTAL_FIELDS_MAX + 1];
				char line[WARP_PORTAL_FIELDS_MAX + 32];

				if (type == WARP_ATTR_PORTAL_ORIGIN &&
				    cstr_attr(data, dlen, WARP_PORTAL_ORIGIN_MAX,
					      text, sizeof(text)) == 0 &&
				    text[0] != '\0') {
					snprintf(line, sizeof(line), "origin %s\n", text);
					append(out, cap, &used, line);
					saw_origin = 1;
				} else if (type == WARP_ATTR_PORTAL_STATE && dlen >= 4) {
					uint32_t state;

					memcpy(&state, data, sizeof(state));
					snprintf(line, sizeof(line), "state %u\n", state);
					append(out, cap, &used, line);
				} else if (type == WARP_ATTR_PORTAL_FIELDS &&
					   cstr_attr(data, dlen, WARP_PORTAL_FIELDS_MAX,
						     text, sizeof(text)) == 0) {
					snprintf(line, sizeof(line), "fields %s\n", text);
					append(out, cap, &used, line);
				}
			}
		}
		off += NLMSG_ALIGN(nh.nlmsg_len);
	}
	return saw_origin ? 0 : -ENOENT;
}

int portal_submit(int fd, uint32_t family, const char *name, const char *value)
{
	struct nb nb;
	unsigned char rx[4096];
	size_t rxlen = 0;
	char payload[WARP_PORTAL_SUBMIT_MAX];
	int rc, n;

	n = snprintf(payload, sizeof(payload), "%s=%s", name, value);
	if (n < 0 || (size_t)n >= sizeof(payload))
		return -EINVAL;
	nb_init(&nb);
	nb_attr_str(&nb, WARP_ATTR_PORTAL_VALUES, payload);
	rc = genl_call(fd, family, WARP_PORTAL_SUBMIT, WARP_GENL_VERSION,
		       NLM_F_ACK, &nb, rx, sizeof(rx), &rxlen);
	nb_free(&nb);
	return rc;
}

int portal_status(int fd, uint32_t family, unsigned *associated, unsigned *tunnel)
{
	struct nb nb;
	unsigned char rx[4096];
	size_t rxlen = 0;
	const unsigned char *data;
	uint16_t dlen;
	int rc, saw_a = 0, saw_t = 0;

	nb_init(&nb);
	rc = genl_call(fd, family, WARP_PORTAL_STATUS, WARP_GENL_VERSION,
		       NLM_F_ACK, &nb, rx, sizeof(rx), &rxlen);
	nb_free(&nb);
	if (rc < 0)
		return rc;
	if (genl_attr(rx, rxlen, WARP_ATTR_ASSOCIATED, &data, &dlen) && dlen >= 1) {
		*associated = data[0];
		saw_a = 1;
	}
	if (genl_attr(rx, rxlen, WARP_ATTR_TUNNEL_UP, &data, &dlen) && dlen >= 1) {
		*tunnel = data[0];
		saw_t = 1;
	}
	return (saw_a && saw_t) ? 0 : -ENOENT;
}

int portal_family(int fd, uint32_t *family)
{
	char text[32];
	int rc;
	unsigned long value;
	char *end = NULL;

	rc = genl_resolve(fd, WARP_GENL_NAME, family);
	if (rc == 0)
		return 0;
	if (read_text_file(WARP_FAMILY_PATH, text, sizeof(text)) < 0)
		return rc;
	value = strtoul(text, &end, 10);
	if (!end || value == 0 || value > 65535)
		return rc;
	*family = (uint32_t)value;
	return 0;
}

int portal_daemon(const char *origin, int go_fd, int status_fd)
{
	int fd, rc;
	uint32_t family = 0;
	char note[32];
	char line[16];

	rc = seal_command("underlay");
	if (rc < 0) {
		fprintf(stderr, "warp-portal: underlay role: %s\n", strerror(-rc));
		write_full(status_fd, "N\n", 2);
		for (;;)
			pause();
	}
	fd = genl_open();
	if (fd < 0) {
		write_full(status_fd, "N\n", 2);
		for (;;)
			pause();
	}
	rc = genl_resolve(fd, WARP_GENL_NAME, &family);
	if (rc < 0) {
		fprintf(stderr, "warp-portal: family: %s\n", strerror(-rc));
		write_full(status_fd, "N\n", 2);
		for (;;)
			pause();
	}
	snprintf(note, sizeof(note), "%u\n", family);
	write_text_file(WARP_FAMILY_PATH, note);
	write_full(status_fd, "R\n", 2);
	if (read_line_fd(go_fd, line, sizeof(line), 120000) < 0) {
		write_full(status_fd, "E\n", 2);
		for (;;)
			pause();
	}
	rc = portal_publish(fd, family, origin);
	if (rc < 0) {
		fprintf(stderr, "warp-portal: publish: %s\n", strerror(-rc));
		write_full(status_fd, "E\n", 2);
	} else {
		write_full(status_fd, "P\n", 2);
	}
	for (;;)
		pause();
}
