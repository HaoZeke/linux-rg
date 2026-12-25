// SPDX-License-Identifier: 0BSD
/*
 * Live guest test for per-netns cfg80211 regulatory domain isolation.
 *
 *   cfg80211-regdom-test           Run all checks and exit 0 on pass.
 *   cfg80211-regdom-test --probe   Print observed values without failing.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <linux/capability.h>
#include <linux/genetlink.h>
#include <linux/netlink.h>
#include <linux/nl80211.h>
#include <poll.h>
#include <sched.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef SOL_NETLINK
#define SOL_NETLINK 270
#endif
#ifndef NETLINK_ADD_MEMBERSHIP
#define NETLINK_ADD_MEMBERSHIP 1
#endif

/* Minimal mac80211_hwsim genetlink constants from drivers/net/wireless/virtual/mac80211_hwsim.h */
#define HWSIM_GENL_NAME			"MAC80211_HWSIM"
#define HWSIM_CMD_NEW_RADIO		4
#define HWSIM_ATTR_REG_CUSTOM_REG	12
#define HWSIM_ATTR_DESTROY_RADIO_ON_CLOSE 16

struct nl_buf {
	uint8_t data[16384];
};

struct reg_info {
	char alpha2[4];
	int dfs_region;
	int rules;
	uint32_t rules_hash;
	int has_cell_base;
	int wiphy_count;
	int global_count;
};

struct reg_event {
	int received;
	uint8_t cmd;
	char alpha2[4];
	int reg_type;
};

static bool g_probe_only;
static int g_failures;

static void check_cond(bool ok, const char *label, const char *detail)
{
	if (ok) {
		printf("regdom: ok %s (%s)\n", label, detail);
		return;
	}
	if (g_probe_only) {
		printf("regdom: observed %s (%s)\n", label, detail);
		return;
	}
	fprintf(stderr, "reason: regdom FAIL %s (%s)\n", label, detail);
	g_failures++;
}

static int nl_open(void)
{
	struct sockaddr_nl sa = { .nl_family = AF_NETLINK };
	int fd;

	fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_GENERIC);
	if (fd < 0)
		return -errno;
	if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
		int err = -errno;

		close(fd);
		return err;
	}
	return fd;
}

static void nla_put(struct nlmsghdr *nlh, uint16_t type, const void *data, size_t len)
{
	struct nlattr *nla = (struct nlattr *)((uint8_t *)nlh + NLMSG_ALIGN(nlh->nlmsg_len));

	nla->nla_type = type;
	nla->nla_len = NLA_HDRLEN + len;
	if (len && data)
		memcpy((uint8_t *)nla + NLA_HDRLEN, data, len);
	nlh->nlmsg_len = NLMSG_ALIGN(nlh->nlmsg_len) + NLA_ALIGN(nla->nla_len);
}

static void nla_put_u32(struct nlmsghdr *nlh, uint16_t type, uint32_t val)
{
	nla_put(nlh, type, &val, sizeof(val));
}

static void nla_put_string(struct nlmsghdr *nlh, uint16_t type, const char *s)
{
	nla_put(nlh, type, s, strlen(s) + 1);
}

static void nla_put_flag(struct nlmsghdr *nlh, uint16_t type)
{
	nla_put(nlh, type, NULL, 0);
}

static int genl_resolve_family(int fd, const char *name, uint16_t *fam_id,
			       const char *mcgrp_name, uint32_t *mcgrp_id)
{
	struct nl_buf req = {}, rsp = {};
	struct nlmsghdr *nlh = (struct nlmsghdr *)req.data;
	struct genlmsghdr *ghdr = NLMSG_DATA(nlh);
	ssize_t n;

	nlh->nlmsg_len = NLMSG_LENGTH(GENL_HDRLEN);
	nlh->nlmsg_type = GENL_ID_CTRL;
	nlh->nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK;
	nlh->nlmsg_seq = 1;
	ghdr->cmd = CTRL_CMD_GETFAMILY;
	ghdr->version = 1;

	nla_put_string(nlh, CTRL_ATTR_FAMILY_NAME, name);
	if (send(fd, nlh, nlh->nlmsg_len, 0) < 0)
		return -errno;

	*fam_id = 0;
	if (mcgrp_id)
		*mcgrp_id = 0;

	for (;;) {
		struct nlmsghdr *h;

		n = recv(fd, rsp.data, sizeof(rsp.data), 0);
		if (n < 0)
			return -errno;
		for (h = (struct nlmsghdr *)rsp.data; NLMSG_OK(h, (size_t)n); h = NLMSG_NEXT(h, n)) {
			if (h->nlmsg_type == NLMSG_ERROR) {
				struct nlmsgerr *e = NLMSG_DATA(h);

				if (e->error)
					return e->error;
				return *fam_id ? 0 : -ENOENT;
			}
			if (h->nlmsg_type != GENL_ID_CTRL)
				continue;

			size_t attrlen = h->nlmsg_len - NLMSG_LENGTH(GENL_HDRLEN);
			struct nlattr *a = (struct nlattr *)((uint8_t *)NLMSG_DATA(h) + GENL_HDRLEN);

			while (attrlen >= NLA_HDRLEN && a->nla_len >= NLA_HDRLEN && a->nla_len <= attrlen) {
				if (a->nla_type == CTRL_ATTR_FAMILY_ID &&
				    a->nla_len >= NLA_HDRLEN + sizeof(uint16_t))
					memcpy(fam_id, (uint8_t *)a + NLA_HDRLEN, sizeof(*fam_id));
				if (mcgrp_name && mcgrp_id && a->nla_type == CTRL_ATTR_MCAST_GROUPS) {
					size_t gl = a->nla_len - NLA_HDRLEN;
					struct nlattr *g = (struct nlattr *)((uint8_t *)a + NLA_HDRLEN);

					while (gl >= NLA_HDRLEN && g->nla_len >= NLA_HDRLEN && g->nla_len <= gl) {
						size_t il = g->nla_len - NLA_HDRLEN;
						struct nlattr *it = (struct nlattr *)((uint8_t *)g + NLA_HDRLEN);
						const char *gname = NULL;
						uint32_t gid = 0;

						while (il >= NLA_HDRLEN && it->nla_len >= NLA_HDRLEN && it->nla_len <= il) {
							if (it->nla_type == CTRL_ATTR_MCAST_GRP_NAME)
								gname = (const char *)((uint8_t *)it + NLA_HDRLEN);
							else if (it->nla_type == CTRL_ATTR_MCAST_GRP_ID &&
								 it->nla_len >= NLA_HDRLEN + sizeof(uint32_t))
								memcpy(&gid, (uint8_t *)it + NLA_HDRLEN, sizeof(gid));
							size_t step = NLA_ALIGN(it->nla_len);

							if (step > il)
								break;
							il -= step;
							it = (struct nlattr *)((uint8_t *)it + step);
						}
						if (gname && !strcmp(gname, mcgrp_name))
							*mcgrp_id = gid;
						size_t step = NLA_ALIGN(g->nla_len);

						if (step > gl)
							break;
						gl -= step;
						g = (struct nlattr *)((uint8_t *)g + step);
					}
				}
				size_t step = NLA_ALIGN(a->nla_len);

				if (step > attrlen)
					break;
				attrlen -= step;
				a = (struct nlattr *)((uint8_t *)a + step);
			}
		}
	}
}

static void parse_reg_attrs(struct nlmsghdr *h, struct reg_info *out)
{
	size_t attrlen = h->nlmsg_len - NLMSG_LENGTH(GENL_HDRLEN);
	struct nlattr *a = (struct nlattr *)((uint8_t *)NLMSG_DATA(h) + GENL_HDRLEN);
	bool has_wiphy = false;
	char alpha2[4] = "??";
	int dfs = -1;
	int rules = 0;
	uint32_t rules_hash = 2166136261u;
	int has_cell_base = 0;

	while (attrlen >= NLA_HDRLEN && a->nla_len >= NLA_HDRLEN && a->nla_len <= attrlen) {
		uint16_t type = a->nla_type & NLA_TYPE_MASK;
		size_t plen = a->nla_len - NLA_HDRLEN;
		uint8_t *pdata = (uint8_t *)a + NLA_HDRLEN;

		if (type == NL80211_ATTR_WIPHY) {
			has_wiphy = true;
		} else if (type == NL80211_ATTR_REG_ALPHA2 && plen >= 2) {
			alpha2[0] = (char)pdata[0];
			alpha2[1] = (char)pdata[1];
			alpha2[2] = '\0';
		} else if (type == NL80211_ATTR_DFS_REGION && plen >= 1) {
			dfs = pdata[0];
		} else if (type == NL80211_ATTR_USER_REG_HINT_TYPE) {
			has_cell_base = 1;
		} else if (type == NL80211_ATTR_REG_RULES) {
			size_t rl = plen;
			struct nlattr *r = (struct nlattr *)pdata;

			for (size_t i = 0; i < plen; i++) {
				rules_hash ^= pdata[i];
				rules_hash *= 16777619u;
			}
			while (rl >= NLA_HDRLEN && r->nla_len >= NLA_HDRLEN && r->nla_len <= rl) {
				rules++;
				size_t step = NLA_ALIGN(r->nla_len);

				if (step > rl)
					break;
				rl -= step;
				r = (struct nlattr *)((uint8_t *)r + step);
			}
		}

		size_t step = NLA_ALIGN(a->nla_len);

		if (step > attrlen)
			break;
		attrlen -= step;
		a = (struct nlattr *)((uint8_t *)a + step);
	}

	if (has_wiphy) {
		out->wiphy_count++;
	} else {
		out->global_count++;
		memcpy(out->alpha2, alpha2, sizeof(out->alpha2));
		out->dfs_region = dfs;
		out->rules = rules;
		out->rules_hash = rules_hash;
		out->has_cell_base = has_cell_base;
	}
}

static int nl80211_get_reg(int fd, uint16_t fam_id, bool dump, struct reg_info *out)
{
	struct nl_buf req = {}, rsp = {};
	struct nlmsghdr *nlh = (struct nlmsghdr *)req.data;
	struct genlmsghdr *ghdr = NLMSG_DATA(nlh);
	ssize_t n;

	memset(out, 0, sizeof(*out));
	strcpy(out->alpha2, "--");
	out->dfs_region = -1;

	nlh->nlmsg_len = NLMSG_LENGTH(GENL_HDRLEN);
	nlh->nlmsg_type = fam_id;
	nlh->nlmsg_flags = NLM_F_REQUEST | (dump ? NLM_F_DUMP : NLM_F_ACK);
	nlh->nlmsg_seq = dump ? 10 : 11;
	ghdr->cmd = NL80211_CMD_GET_REG;
	ghdr->version = 1;

	if (send(fd, nlh, nlh->nlmsg_len, 0) < 0)
		return -errno;

	for (;;) {
		struct nlmsghdr *h;

		n = recv(fd, rsp.data, sizeof(rsp.data), 0);
		if (n < 0)
			return -errno;
		for (h = (struct nlmsghdr *)rsp.data; NLMSG_OK(h, (size_t)n); h = NLMSG_NEXT(h, n)) {
			if (h->nlmsg_type == NLMSG_DONE)
				return 0;
			if (h->nlmsg_type == NLMSG_ERROR) {
				struct nlmsgerr *e = NLMSG_DATA(h);

				return e->error;
			}
			if (h->nlmsg_type == fam_id)
				parse_reg_attrs(h, out);
		}
	}
}

static int nl80211_req_set_reg(int fd, uint16_t fam_id, const char *alpha2)
{
	struct nl_buf req = {}, rsp = {};
	struct nlmsghdr *nlh = (struct nlmsghdr *)req.data;
	struct genlmsghdr *ghdr = NLMSG_DATA(nlh);
	ssize_t n;

	nlh->nlmsg_len = NLMSG_LENGTH(GENL_HDRLEN);
	nlh->nlmsg_type = fam_id;
	nlh->nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK;
	nlh->nlmsg_seq = 20;
	ghdr->cmd = NL80211_CMD_REQ_SET_REG;
	ghdr->version = 1;

	nla_put_string(nlh, NL80211_ATTR_REG_ALPHA2, alpha2);
	if (send(fd, nlh, nlh->nlmsg_len, 0) < 0)
		return -errno;

	for (;;) {
		struct nlmsghdr *h;

		n = recv(fd, rsp.data, sizeof(rsp.data), 0);
		if (n < 0)
			return -errno;
		for (h = (struct nlmsghdr *)rsp.data; NLMSG_OK(h, (size_t)n); h = NLMSG_NEXT(h, n)) {
			if (h->nlmsg_type == NLMSG_ERROR) {
				struct nlmsgerr *e = NLMSG_DATA(h);

				return e->error;
			}
		}
	}
}

static int nl80211_open_reg_listener(uint16_t *fam_out)
{
	uint16_t fam_id = 0;
	uint32_t mcgrp_id = 0;
	int fd, err;

	fd = nl_open();
	if (fd < 0)
		return fd;
	err = genl_resolve_family(fd, NL80211_GENL_NAME, &fam_id,
				  NL80211_MULTICAST_GROUP_REG, &mcgrp_id);
	if (err < 0 || !mcgrp_id) {
		close(fd);
		return err < 0 ? err : -ENOENT;
	}
	if (setsockopt(fd, SOL_NETLINK, NETLINK_ADD_MEMBERSHIP,
		       &mcgrp_id, sizeof(mcgrp_id)) < 0) {
		err = -errno;
		close(fd);
		return err;
	}
	if (fam_out)
		*fam_out = fam_id;
	return fd;
}

static void drain_events(int fd)
{
	struct nl_buf buf;
	struct pollfd pfd = { .fd = fd, .events = POLLIN };

	while (poll(&pfd, 1, 0) > 0) {
		if (recv(fd, buf.data, sizeof(buf.data), MSG_DONTWAIT) <= 0)
			break;
	}
}

static int wait_reg_event(int fd, uint16_t fam_id, int timeout_ms,
			  const char *want_alpha2, struct reg_event *ev)
{
	struct nl_buf buf;
	int elapsed = 0;

	memset(ev, 0, sizeof(*ev));
	strcpy(ev->alpha2, "--");
	ev->reg_type = -1;

	while (elapsed < timeout_ms) {
		struct pollfd pfd = { .fd = fd, .events = POLLIN };
		int slice = timeout_ms - elapsed;
		int r;

		if (slice > 50)
			slice = 50;
		r = poll(&pfd, 1, slice);
		if (r < 0)
			return -errno;
		if (r == 0) {
			elapsed += slice;
			continue;
		}
		ssize_t n = recv(fd, buf.data, sizeof(buf.data), 0);

		if (n < 0)
			return -errno;
		for (struct nlmsghdr *h = (struct nlmsghdr *)buf.data;
		     NLMSG_OK(h, (size_t)n); h = NLMSG_NEXT(h, n)) {
			if (h->nlmsg_type != fam_id)
				continue;
			struct genlmsghdr *g = NLMSG_DATA(h);

			if (g->cmd != NL80211_CMD_REG_CHANGE &&
			    g->cmd != NL80211_CMD_WIPHY_REG_CHANGE &&
			    g->cmd != NL80211_CMD_REG_BEACON_HINT)
				continue;

			ev->received++;
			ev->cmd = g->cmd;
			size_t attrlen = h->nlmsg_len - NLMSG_LENGTH(GENL_HDRLEN);
			struct nlattr *a = (struct nlattr *)((uint8_t *)NLMSG_DATA(h) + GENL_HDRLEN);

			while (attrlen >= NLA_HDRLEN && a->nla_len >= NLA_HDRLEN && a->nla_len <= attrlen) {
				uint16_t type = a->nla_type & NLA_TYPE_MASK;
				size_t plen = a->nla_len - NLA_HDRLEN;
				uint8_t *pdata = (uint8_t *)a + NLA_HDRLEN;

				if (type == NL80211_ATTR_REG_ALPHA2 && plen >= 2) {
					ev->alpha2[0] = (char)pdata[0];
					ev->alpha2[1] = (char)pdata[1];
					ev->alpha2[2] = '\0';
				} else if (type == NL80211_ATTR_REG_TYPE && plen >= 1) {
					ev->reg_type = pdata[0];
					if (ev->reg_type == NL80211_REGDOM_TYPE_WORLD)
						strcpy(ev->alpha2, "00");
				}
				size_t step = NLA_ALIGN(a->nla_len);

				if (step > attrlen)
					break;
				attrlen -= step;
				a = (struct nlattr *)((uint8_t *)a + step);
			}
			if (!want_alpha2 || !strcmp(ev->alpha2, want_alpha2))
				return 1;
		}
	}
	return ev->received > 0 ? 1 : 0;
}

static int create_hwsim_custom_radio(void)
{
	struct nl_buf req = {}, rsp = {};
	struct nlmsghdr *nlh = (struct nlmsghdr *)req.data;
	struct genlmsghdr *ghdr = NLMSG_DATA(nlh);
	uint16_t fam_id = 0;
	int fd, err;
	ssize_t n;

	fd = nl_open();
	if (fd < 0)
		return fd;
	err = genl_resolve_family(fd, HWSIM_GENL_NAME, &fam_id, NULL, NULL);
	if (err < 0) {
		close(fd);
		return err;
	}

	nlh->nlmsg_len = NLMSG_LENGTH(GENL_HDRLEN);
	nlh->nlmsg_type = fam_id;
	nlh->nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK;
	nlh->nlmsg_seq = 30;
	ghdr->cmd = HWSIM_CMD_NEW_RADIO;
	ghdr->version = 1;

	nla_put_u32(nlh, HWSIM_ATTR_REG_CUSTOM_REG, 0);
	nla_put_flag(nlh, HWSIM_ATTR_DESTROY_RADIO_ON_CLOSE);

	if (send(fd, nlh, nlh->nlmsg_len, 0) < 0) {
		err = -errno;
		close(fd);
		return err;
	}

	for (;;) {
		struct nlmsghdr *h;

		n = recv(fd, rsp.data, sizeof(rsp.data), 0);
		if (n < 0) {
			err = -errno;
			close(fd);
			return err;
		}
		for (h = (struct nlmsghdr *)rsp.data; NLMSG_OK(h, (size_t)n); h = NLMSG_NEXT(h, n)) {
			if (h->nlmsg_type == NLMSG_ERROR) {
				struct nlmsgerr *e = NLMSG_DATA(h);

				if (e->error < 0) {
					close(fd);
					return e->error;
				}
				return fd;
			}
		}
	}
}

static int create_netns_fd(void)
{
	int pfd[2];
	pid_t pid;
	int nsfd;
	char path[64];
	char b = 0;

	if (pipe(pfd) < 0)
		return -errno;
	pid = fork();
	if (pid < 0) {
		close(pfd[0]);
		close(pfd[1]);
		return -errno;
	}
	if (pid == 0) {
		close(pfd[0]);
		if (unshare(CLONE_NEWNET) < 0)
			_exit(1);
		if (write(pfd[1], "1", 1) != 1)
			_exit(1);
		pause();
		_exit(0);
	}
	close(pfd[1]);
	if (read(pfd[0], &b, 1) != 1) {
		close(pfd[0]);
		kill(pid, SIGKILL);
		waitpid(pid, NULL, 0);
		return -EIO;
	}
	close(pfd[0]);
	snprintf(path, sizeof(path), "/proc/%d/ns/net", pid);
	nsfd = open(path, O_RDONLY | O_CLOEXEC);
	kill(pid, SIGKILL);
	waitpid(pid, NULL, 0);
	return nsfd < 0 ? -errno : nsfd;
}

static int read_sysctl(const char *path, char *buf, size_t sz)
{
	int fd = open(path, O_RDONLY);
	ssize_t n;

	if (fd < 0)
		return -errno;
	n = read(fd, buf, sz - 1);
	if (n < 0) {
		int err = -errno;

		close(fd);
		return err;
	}
	close(fd);
	buf[n] = '\0';
	while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r'))
		buf[--n] = '\0';
	return 0;
}

static int write_sysctl(const char *path, const char *val)
{
	int fd = open(path, O_WRONLY);
	ssize_t n;

	if (fd < 0)
		return -errno;
	n = write(fd, val, strlen(val));
	if (n < 0) {
		int err = -errno;

		close(fd);
		return err;
	}
	close(fd);
	return 0;
}

static int run_unpriv_query(int nsfd, uint16_t fam_id, struct reg_info *doit_out,
			    struct reg_info *dump_out, int *sysctl_wr_err,
			    int *nl_set_err)
{
	int pfd[2];
	pid_t pid;
	struct {
		struct reg_info doit_r;
		struct reg_info dump_r;
		int sysctl_err;
		int nl_err;
		int status;
	} res = {};

	if (pipe(pfd) < 0)
		return -errno;
	pid = fork();
	if (pid < 0) {
		close(pfd[0]);
		close(pfd[1]);
		return -errno;
	}
	if (pid == 0) {
		gid_t unused = 0;
		int fd;

		close(pfd[0]);
		if (setns(nsfd, CLONE_NEWNET) < 0 ||
		    setgroups(0, &unused) < 0 ||
		    setregid(65534, 65534) < 0 ||
		    setreuid(65534, 65534) < 0) {
			res.status = -errno;
			goto child_out;
		}
		fd = nl_open();
		if (fd < 0) {
			res.status = fd;
			goto child_out;
		}
		res.status = nl80211_get_reg(fd, fam_id, false, &res.doit_r);
		if (res.status == 0)
			res.status = nl80211_get_reg(fd, fam_id, true, &res.dump_r);
		res.nl_err = nl80211_req_set_reg(fd, fam_id, "FR");
		close(fd);
		res.sysctl_err = write_sysctl("/proc/sys/net/cfg80211/regdom", "FR\n");
child_out:
		if (write(pfd[1], &res, sizeof(res)) != (ssize_t)sizeof(res))
			_exit(2);
		_exit(0);
	}
	close(pfd[1]);
	ssize_t n = read(pfd[0], &res, sizeof(res));

	close(pfd[0]);
	waitpid(pid, NULL, 0);
	if (n != (ssize_t)sizeof(res))
		return -EIO;
	*doit_out = res.doit_r;
	*dump_out = res.dump_r;
	*sysctl_wr_err = res.sysctl_err;
	*nl_set_err = res.nl_err;
	return res.status;
}

static int run_capless_uid0_check(int nsfd, uint16_t fam_id,
				  int *sysctl_wr_err, int *nl_set_err)
{
	int pfd[2];
	pid_t pid;
	struct {
		int sysctl_err;
		int nl_err;
		int status;
	} res = {};

	if (pipe(pfd) < 0)
		return -errno;
	pid = fork();
	if (pid < 0) {
		close(pfd[0]);
		close(pfd[1]);
		return -errno;
	}
	if (pid == 0) {
		struct __user_cap_header_struct hdr = {
			.version = _LINUX_CAPABILITY_VERSION_3,
			.pid = 0,
		};
		struct __user_cap_data_struct data[2] = {};
		int fd;

		close(pfd[0]);
		if (setns(nsfd, CLONE_NEWNET) < 0 ||
		    syscall(SYS_capset, &hdr, data) < 0) {
			res.status = -errno;
			goto child_out;
		}
		res.sysctl_err = write_sysctl("/proc/sys/net/cfg80211/regdom", "FR\n");
		fd = nl_open();
		if (fd < 0) {
			res.status = fd;
			goto child_out;
		}
		res.nl_err = nl80211_req_set_reg(fd, fam_id, "FR");
		close(fd);
child_out:
		if (write(pfd[1], &res, sizeof(res)) != (ssize_t)sizeof(res))
			_exit(2);
		_exit(0);
	}
	close(pfd[1]);
	ssize_t n = read(pfd[0], &res, sizeof(res));

	close(pfd[0]);
	waitpid(pid, NULL, 0);
	if (n != (ssize_t)sizeof(res))
		return -EIO;
	*sysctl_wr_err = res.sysctl_err;
	*nl_set_err = res.nl_err;
	return res.status;
}

static int write_proc_str(const char *path, const char *s)
{
	int fd = open(path, O_WRONLY);
	ssize_t n;

	if (fd < 0)
		return -errno;
	n = write(fd, s, strlen(s));
	if (n < 0) {
		int err = -errno;

		close(fd);
		return err;
	}
	close(fd);
	return 0;
}

static int run_userns_own_netns_check(uint16_t fam_id, char init_a2[4],
				      char sysctl_a2[4], char nl_a2[4],
				      int *sysctl_err, int *nl_err)
{
	int pfd[2];
	pid_t pid;
	struct {
		char init_a2[4];
		char sysctl_a2[4];
		char nl_a2[4];
		int sysctl_err;
		int nl_err;
		int status;
	} res = {};

	strcpy(res.init_a2, "--");
	strcpy(res.sysctl_a2, "--");
	strcpy(res.nl_a2, "--");
	if (pipe(pfd) < 0)
		return -errno;
	pid = fork();
	if (pid < 0) {
		close(pfd[0]);
		close(pfd[1]);
		return -errno;
	}
	if (pid == 0) {
		gid_t unused = 0;
		struct reg_info r = {};
		int fd;

		close(pfd[0]);
		if (setgroups(0, &unused) < 0 ||
		    setregid(65534, 65534) < 0 ||
		    setreuid(65534, 65534) < 0 ||
		    prctl(PR_SET_DUMPABLE, 1, 0, 0, 0) < 0 ||
		    unshare(CLONE_NEWUSER | CLONE_NEWNET) < 0) {
			res.status = -errno;
			goto child_out;
		}
		if ((res.status = write_proc_str("/proc/self/setgroups", "deny")) < 0 ||
		    (res.status = write_proc_str("/proc/self/uid_map", "0 65534 1\n")) < 0 ||
		    (res.status = write_proc_str("/proc/self/gid_map", "0 65534 1\n")) < 0)
			goto child_out;
		fd = nl_open();
		if (fd < 0) {
			res.status = fd;
			goto child_out;
		}
		res.status = nl80211_get_reg(fd, fam_id, false, &r);
		if (res.status == 0)
			memcpy(res.init_a2, r.alpha2, sizeof(res.init_a2));
		res.sysctl_err = write_sysctl("/proc/sys/net/cfg80211/regdom", "CA\n");
		if (res.sysctl_err == 0 && nl80211_get_reg(fd, fam_id, false, &r) == 0)
			memcpy(res.sysctl_a2, r.alpha2, sizeof(res.sysctl_a2));
		res.nl_err = nl80211_req_set_reg(fd, fam_id, "NL");
		if (res.nl_err == 0 && nl80211_get_reg(fd, fam_id, false, &r) == 0)
			memcpy(res.nl_a2, r.alpha2, sizeof(res.nl_a2));
		close(fd);
child_out:
		if (write(pfd[1], &res, sizeof(res)) != (ssize_t)sizeof(res))
			_exit(2);
		_exit(0);
	}
	close(pfd[1]);
	ssize_t n = read(pfd[0], &res, sizeof(res));

	close(pfd[0]);
	waitpid(pid, NULL, 0);
	if (n != (ssize_t)sizeof(res))
		return -EIO;
	memcpy(init_a2, res.init_a2, 4);
	memcpy(sysctl_a2, res.sysctl_a2, 4);
	memcpy(nl_a2, res.nl_a2, 4);
	*sysctl_err = res.sysctl_err;
	*nl_err = res.nl_err;
	return res.status;
}

static int run_userns_init_net_denied_check(uint16_t fam_id, int *nl_err)
{
	int pfd[2];
	pid_t pid;
	struct {
		int nl_err;
		int status;
	} res = {};

	if (pipe(pfd) < 0)
		return -errno;
	pid = fork();
	if (pid < 0) {
		close(pfd[0]);
		close(pfd[1]);
		return -errno;
	}
	if (pid == 0) {
		gid_t unused = 0;
		int fd;

		close(pfd[0]);
		if (setgroups(0, &unused) < 0 ||
		    setregid(65534, 65534) < 0 ||
		    setreuid(65534, 65534) < 0 ||
		    prctl(PR_SET_DUMPABLE, 1, 0, 0, 0) < 0 ||
		    unshare(CLONE_NEWUSER) < 0) {
			res.status = -errno;
			goto child_out;
		}
		if ((res.status = write_proc_str("/proc/self/setgroups", "deny")) < 0 ||
		    (res.status = write_proc_str("/proc/self/uid_map", "0 65534 1\n")) < 0 ||
		    (res.status = write_proc_str("/proc/self/gid_map", "0 65534 1\n")) < 0)
			goto child_out;
		fd = nl_open();
		if (fd < 0) {
			res.status = fd;
			goto child_out;
		}
		res.nl_err = nl80211_req_set_reg(fd, fam_id, "FR");
		close(fd);
child_out:
		if (write(pfd[1], &res, sizeof(res)) != (ssize_t)sizeof(res))
			_exit(2);
		_exit(0);
	}
	close(pfd[1]);
	ssize_t n = read(pfd[0], &res, sizeof(res));

	close(pfd[0]);
	waitpid(pid, NULL, 0);
	if (n != (ssize_t)sizeof(res))
		return -EIO;
	*nl_err = res.nl_err;
	return res.status;
}

int main(int argc, char **argv)
{
	int init_ns, ns_iso, ns_other;
	int init_ev_fd, iso_ev_fd, other_ev_fd;
	int init_nl, iso_nl, other_nl;
	int hwsim_fd;
	uint16_t fam_id = 0;
	struct reg_info r_do, r_dump;
	struct reg_event ev;
	char sysctl_val[32];
	char detail[256];
	int err, sysctl_wr_err = 0, nl_set_err = 0;

	if (argc == 2 && !strcmp(argv[1], "--probe"))
		g_probe_only = true;
	else if (argc != 1) {
		fprintf(stderr, "usage: %s [--probe]\n", argv[0]);
		return 2;
	}

	init_ns = open("/proc/self/ns/net", O_RDONLY | O_CLOEXEC);
	if (init_ns < 0) {
		perror("open /proc/self/ns/net");
		return 1;
	}

	init_ev_fd = nl80211_open_reg_listener(&fam_id);
	if (init_ev_fd < 0) {
		fprintf(stderr, "reason: nl80211 unavailable (%d)\n", init_ev_fd);
		return 1;
	}
	init_nl = nl_open();
	if (init_nl < 0)
		return 1;

	/* 1. Create a custom-reg hwsim radio in init_net and set init_net country to US. */
	hwsim_fd = create_hwsim_custom_radio();
	snprintf(detail, sizeof(detail), "fd=%d", hwsim_fd);
	check_cond(hwsim_fd >= 0, "init_net-hwsim-custom-radio", detail);

	drain_events(init_ev_fd);
	err = nl80211_req_set_reg(init_nl, fam_id, "US");
	if (err == 0)
		wait_reg_event(init_ev_fd, fam_id, 3000, "US", &ev);
	else
		memset(&ev, 0, sizeof(ev));

	err = nl80211_get_reg(init_nl, fam_id, false, &r_do);
	snprintf(detail, sizeof(detail), "err=%d alpha2=%s dfs=%d rules=%d",
		 err, r_do.alpha2, r_do.dfs_region, r_do.rules);
	check_cond(err == 0 && !strcmp(r_do.alpha2, "US") && r_do.rules > 0,
		   "init_net-get-reg-do-US", detail);

	err = nl80211_get_reg(init_nl, fam_id, true, &r_dump);
	snprintf(detail, sizeof(detail), "err=%d global=%s wiphy_count=%d",
		 err, r_dump.alpha2, r_dump.wiphy_count);
	check_cond(err == 0 && !strcmp(r_dump.alpha2, "US") && r_dump.wiphy_count >= 1,
		   "init_net-get-reg-dump-US", detail);

	err = read_sysctl("/proc/sys/net/cfg80211/regdom", sysctl_val, sizeof(sysctl_val));
	snprintf(detail, sizeof(detail), "read_err=%d val=%s", err, err == 0 ? sysctl_val : "missing");
	check_cond(err == 0 && !strcmp(sysctl_val, "US"), "init_net-sysctl-read", detail);

	err = write_sysctl("/proc/sys/net/cfg80211/regdom", "GB\n");
	snprintf(detail, sizeof(detail), "write_err=%d", err);
	check_cond(err == -EOPNOTSUPP || err == -EACCES, "init_net-sysctl-ro", detail);

	/* 2. Create two isolated netns namespaces and open nl80211 sockets inside them. */
	ns_iso = create_netns_fd();
	ns_other = create_netns_fd();
	if (ns_iso < 0 || ns_other < 0) {
		fprintf(stderr, "reason: failed to create netns\n");
		return 1;
	}

	if (setns(ns_iso, CLONE_NEWNET) < 0)
		return 1;
	iso_ev_fd = nl80211_open_reg_listener(NULL);
	iso_nl = nl_open();

	if (setns(ns_other, CLONE_NEWNET) < 0)
		return 1;
	other_ev_fd = nl80211_open_reg_listener(NULL);
	other_nl = nl_open();

	if (setns(init_ns, CLONE_NEWNET) < 0)
		return 1;

	/* 3. Unprivileged query inside isolated netns must see world "00" and 0 host wiphys. */
	err = run_unpriv_query(ns_iso, fam_id, &r_do, &r_dump, &sysctl_wr_err, &nl_set_err);
	uint32_t world_rules_hash = r_do.rules_hash;

	snprintf(detail, sizeof(detail), "err=%d doit=%s dump=%s wiphy_count=%d cell=%d",
		 err, r_do.alpha2, r_dump.alpha2, r_dump.wiphy_count, r_do.has_cell_base);
	check_cond(err == 0 && !strcmp(r_do.alpha2, "00") &&
		   !strcmp(r_dump.alpha2, "00") && r_dump.wiphy_count == 0 &&
		   r_do.has_cell_base == 0 && r_dump.has_cell_base == 0,
		   "isolated-netns-default-world-no-wiphy-leak", detail);

	snprintf(detail, sizeof(detail), "sysctl_err=%d nl_err=%d", sysctl_wr_err, nl_set_err);
	check_cond(sysctl_wr_err == -EACCES && nl_set_err == -EPERM,
		   "isolated-netns-unpriv-writes-refused", detail);

	/* 3b. uid 0 without CAP_NET_ADMIN must still be refused on sysctl and nl80211. */
	if (!g_probe_only) {
		int cap_sysctl_err = 0, cap_nl_err = 0;

		err = run_capless_uid0_check(ns_iso, fam_id, &cap_sysctl_err, &cap_nl_err);
		snprintf(detail, sizeof(detail), "err=%d sysctl_err=%d nl_err=%d",
			 err, cap_sysctl_err, cap_nl_err);
		check_cond(err == 0 && cap_sysctl_err == -EPERM && cap_nl_err == -EPERM,
			   "isolated-netns-capless-uid0-refused", detail);
	}

	/* 4. Per-netns sysctl synthetic country override ("JP") and validation. */
	if (setns(ns_iso, CLONE_NEWNET) < 0)
		return 1;

	err = read_sysctl("/proc/sys/net/cfg80211/regdom", sysctl_val, sizeof(sysctl_val));
	snprintf(detail, sizeof(detail), "err=%d val=%s", err, err == 0 ? sysctl_val : "missing");
	check_cond(err == 0 && !strcmp(sysctl_val, "00"), "isolated-netns-sysctl-default", detail);

	{
		int e1 = write_sysctl("/proc/sys/net/cfg80211/regdom", "12\n");
		int e2 = write_sysctl("/proc/sys/net/cfg80211/regdom", "USA\n");
		int e3 = write_sysctl("/proc/sys/net/cfg80211/regdom", "99\n");

		snprintf(detail, sizeof(detail), "12=%d USA=%d 99=%d", e1, e2, e3);
		check_cond(e1 == -EINVAL && e2 == -EINVAL && e3 == -EINVAL,
			   "isolated-netns-sysctl-invalid-rejected", detail);
	}

	drain_events(init_ev_fd);
	drain_events(iso_ev_fd);
	drain_events(other_ev_fd);

	err = write_sysctl("/proc/sys/net/cfg80211/regdom", "JP\n");
	snprintf(detail, sizeof(detail), "write_err=%d", err);
	check_cond(err == 0, "isolated-netns-sysctl-set-JP", detail);

	if (err == 0) {
		wait_reg_event(iso_ev_fd, fam_id, 1000, "JP", &ev);
		snprintf(detail, sizeof(detail), "received=%d alpha2=%s", ev.received, ev.alpha2);
		check_cond(ev.received >= 1 && !strcmp(ev.alpha2, "JP"),
			   "isolated-netns-local-event-JP", detail);
	}

	{
		int dump_err;

		err = nl80211_get_reg(iso_nl, fam_id, false, &r_do);
		dump_err = nl80211_get_reg(iso_nl, fam_id, true, &r_dump);
		snprintf(detail, sizeof(detail),
			 "doit=%s dfs=%d rules=%d regdb_diff=%d dump=%s dump_err=%d wiphy_count=%d",
			 r_do.alpha2, r_do.dfs_region, r_do.rules,
			 r_do.rules_hash != world_rules_hash ? 1 : 0,
			 r_dump.alpha2, dump_err, r_dump.wiphy_count);
		check_cond(err == 0 && dump_err == 0 && !strcmp(r_do.alpha2, "JP") &&
			   r_do.dfs_region == 3 && r_do.rules > 0 &&
			   r_do.rules_hash != world_rules_hash &&
			   !strcmp(r_dump.alpha2, "JP") && r_dump.wiphy_count == 0 &&
			   r_do.has_cell_base == 0 && r_dump.has_cell_base == 0,
			   "isolated-netns-synthetic-JP", detail);
	}

	/* Verify init_net and sibling netns were untouched and received 0 events. */
	wait_reg_event(init_ev_fd, fam_id, 250, NULL, &ev);
	nl80211_get_reg(init_nl, fam_id, false, &r_do);
	snprintf(detail, sizeof(detail), "init_events=%d init_alpha2=%s", ev.received, r_do.alpha2);
	check_cond(ev.received == 0 && !strcmp(r_do.alpha2, "US"),
		   "init_net-unaffected-by-netns-JP", detail);

	wait_reg_event(other_ev_fd, fam_id, 250, NULL, &ev);
	nl80211_get_reg(other_nl, fam_id, false, &r_do);
	snprintf(detail, sizeof(detail), "other_events=%d other_alpha2=%s", ev.received, r_do.alpha2);
	check_cond(ev.received == 0 && !strcmp(r_do.alpha2, "00"),
		   "sibling-netns-unaffected-by-netns-JP", detail);

	/* 5. Per-netns NL80211_CMD_REQ_SET_REG ("IS") stays scoped to ns_iso. */
	if (!g_probe_only) {
		drain_events(init_ev_fd);
		drain_events(iso_ev_fd);
		drain_events(other_ev_fd);

		err = nl80211_req_set_reg(iso_nl, fam_id, "IS");
		wait_reg_event(iso_ev_fd, fam_id, 1000, "IS", &ev);
		nl80211_get_reg(iso_nl, fam_id, false, &r_do);
		read_sysctl("/proc/sys/net/cfg80211/regdom", sysctl_val, sizeof(sysctl_val));
		snprintf(detail, sizeof(detail), "err=%d ev=%d doit=%s sysctl=%s",
			 err, ev.received, r_do.alpha2, sysctl_val);
		check_cond(err == 0 && ev.received >= 1 && !strcmp(r_do.alpha2, "IS") &&
			   !strcmp(sysctl_val, "IS"),
			   "isolated-netns-nl80211-set-IS", detail);

		wait_reg_event(init_ev_fd, fam_id, 250, NULL, &ev);
		nl80211_get_reg(init_nl, fam_id, false, &r_do);
		snprintf(detail, sizeof(detail), "init_events=%d init_alpha2=%s", ev.received, r_do.alpha2);
		check_cond(ev.received == 0 && !strcmp(r_do.alpha2, "US"),
			   "init_net-unaffected-by-nl80211-IS", detail);

		/* Reset ns_iso back to world "00". */
		err = write_sysctl("/proc/sys/net/cfg80211/regdom", "00\n");
		nl80211_get_reg(iso_nl, fam_id, false, &r_do);
		snprintf(detail, sizeof(detail), "err=%d doit=%s", err, r_do.alpha2);
		check_cond(err == 0 && !strcmp(r_do.alpha2, "00"),
			   "isolated-netns-reset-world-00", detail);

		/* 5b. Unprivileged userns-owned netns can manage its own regdom, not init_net. */
		if (setns(init_ns, CLONE_NEWNET) < 0)
			return 1;
		drain_events(init_ev_fd);
		{
			char u_init[4], u_sys[4], u_nl[4];
			int u_sys_err = 0, u_nl_err = 0, u_init_net_err = 0;

			err = run_userns_own_netns_check(fam_id, u_init, u_sys, u_nl,
							 &u_sys_err, &u_nl_err);
			wait_reg_event(init_ev_fd, fam_id, 250, NULL, &ev);
			nl80211_get_reg(init_nl, fam_id, false, &r_do);
			snprintf(detail, sizeof(detail),
				 "err=%d init=%s sys=%s(%d) nl=%s(%d) host=%s host_ev=%d",
				 err, u_init, u_sys, u_sys_err, u_nl, u_nl_err,
				 r_do.alpha2, ev.received);
			check_cond(err == 0 && !strcmp(u_init, "00") &&
				   u_sys_err == 0 && !strcmp(u_sys, "CA") &&
				   u_nl_err == 0 && !strcmp(u_nl, "NL") &&
				   !strcmp(r_do.alpha2, "US") && ev.received == 0,
				   "userns-owned-netns-isolated-override", detail);

			err = run_userns_init_net_denied_check(fam_id, &u_init_net_err);
			snprintf(detail, sizeof(detail), "err=%d nl_err=%d", err, u_init_net_err);
			check_cond(err == 0 && u_init_net_err == -EPERM,
				   "userns-admin-init_net-set-denied", detail);
		}
	}

	/* 6. Host regdom change ("US" -> "DE") must notify init_net ONLY, not isolated netns. */
	if (setns(init_ns, CLONE_NEWNET) < 0)
		return 1;

	drain_events(init_ev_fd);
	drain_events(iso_ev_fd);
	drain_events(other_ev_fd);

	err = nl80211_req_set_reg(init_nl, fam_id, "DE");
	wait_reg_event(init_ev_fd, fam_id, 3000, "DE", &ev);
	nl80211_get_reg(init_nl, fam_id, false, &r_do);
	snprintf(detail, sizeof(detail), "err=%d init_events=%d ev_alpha2=%s doit=%s",
		 err, ev.received, ev.alpha2, r_do.alpha2);
	check_cond(err == 0 && ev.received >= 1 && !strcmp(ev.alpha2, "DE") &&
		   !strcmp(r_do.alpha2, "DE"),
		   "init_net-transition-to-DE", detail);

	wait_reg_event(iso_ev_fd, fam_id, 500, NULL, &ev);
	nl80211_get_reg(iso_nl, fam_id, false, &r_do);
	snprintf(detail, sizeof(detail), "iso_events=%d ev_alpha2=%s doit=%s",
		 ev.received, ev.alpha2, r_do.alpha2);
	check_cond(ev.received == 0 && !strcmp(r_do.alpha2, "00"),
		   "isolated-netns-no-host-change-event", detail);

	wait_reg_event(other_ev_fd, fam_id, 250, NULL, &ev);
	nl80211_get_reg(other_nl, fam_id, false, &r_do);
	snprintf(detail, sizeof(detail), "other_events=%d ev_alpha2=%s doit=%s",
		 ev.received, ev.alpha2, r_do.alpha2);
	check_cond(ev.received == 0 && !strcmp(r_do.alpha2, "00"),
		   "sibling-netns-no-host-change-event", detail);

	/* 7. KASAN/RCU teardown churn: create, configure, and destroy 8 short-lived netns. */
	if (!g_probe_only) {
		const char *codes[] = { "GB", "FR", "CA", "AU", "SE", "NO", "FI", "00" };
		bool churn_ok = true;

		for (size_t i = 0; i < sizeof(codes) / sizeof(codes[0]); i++) {
			int nfd = create_netns_fd();

			if (nfd < 0 || setns(nfd, CLONE_NEWNET) < 0) {
				churn_ok = false;
				if (nfd >= 0)
					close(nfd);
				break;
			}
			char line[8];

			snprintf(line, sizeof(line), "%s\n", codes[i]);
			if (write_sysctl("/proc/sys/net/cfg80211/regdom", line) != 0)
				churn_ok = false;
			setns(init_ns, CLONE_NEWNET);
			close(nfd);
		}
		check_cond(churn_ok, "netns-teardown-rcu-churn", "8 namespaces");
	}

	if (hwsim_fd >= 0)
		close(hwsim_fd);
	close(init_ev_fd);
	close(iso_ev_fd);
	close(other_ev_fd);
	close(init_nl);
	close(iso_nl);
	close(other_nl);
	close(ns_iso);
	close(ns_other);
	close(init_ns);

	return g_failures ? 1 : 0;
}
