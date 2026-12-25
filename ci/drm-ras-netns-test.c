// SPDX-License-Identifier: 0BSD
/*
 * Guest probe for the drm-ras generic netlink family.
 *
 * The node list is global. A list-nodes dump from a network namespace
 * other than the initial one returns EPERM. Joining the error-report
 * multicast group without CAP_NET_ADMIN returns EPERM, including in the
 * initial namespace. Root in the initial namespace can list nodes and
 * join the group.
 *
 *   drm-ras-netns-test            Check those results.
 *   drm-ras-netns-test --observe  Print each result and exit 0.
 *
 * The non-init probe keeps the initial user namespace, so GENL_ADMIN_PERM
 * still passes and only the namespace check can refuse it. The
 * "unshare -U -r -n" probe is a new user namespace as well as a new
 * network namespace.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <linux/genetlink.h>
#include <linux/netlink.h>
#include <sched.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#define DRM_RAS_FAMILY "drm-ras"
#define DRM_RAS_GROUP "error-report"
#define DRM_RAS_LIST_NODES 1

struct probe {
	int setup;
	int err;
};

static int nla_put(struct nlmsghdr *nlh, uint16_t type, const void *data, size_t len)
{
	struct nlattr *nla;
	size_t need = NLA_ALIGN(nlh->nlmsg_len) + NLA_HDRLEN + NLA_ALIGN(len);

	if (need > 4096)
		return -EMSGSIZE;
	nlh->nlmsg_len = NLA_ALIGN(nlh->nlmsg_len);
	nla = (struct nlattr *)((uint8_t *)nlh + nlh->nlmsg_len);
	nla->nla_type = type;
	nla->nla_len = NLA_HDRLEN + len;
	if (len && data)
		memcpy((uint8_t *)nla + NLA_HDRLEN, data, len);
	nlh->nlmsg_len += NLA_ALIGN(nla->nla_len);
	return 0;
}

static int nl_open(void)
{
	struct sockaddr_nl addr = { .nl_family = AF_NETLINK };
	struct timeval tv = { .tv_sec = 2 };
	int fd;

	fd = socket(AF_NETLINK, SOCK_RAW, NETLINK_GENERIC);
	if (fd < 0)
		return -errno;
	if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
		int err = errno;

		close(fd);
		errno = err;
		return -err;
	}
	if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) < 0) {
		int err = errno;

		close(fd);
		errno = err;
		return -err;
	}
	return fd;
}

static int resolve_family(int fd, uint16_t *fam, uint32_t *group)
{
	uint8_t reqbuf[256];
	uint8_t rspbuf[8192];
	struct nlmsghdr *nlh = (struct nlmsghdr *)reqbuf;
	struct genlmsghdr *gh = (struct genlmsghdr *)NLMSG_DATA(nlh);
	ssize_t n;

	memset(reqbuf, 0, sizeof(reqbuf));
	nlh->nlmsg_len = NLMSG_LENGTH(GENL_HDRLEN);
	nlh->nlmsg_type = GENL_ID_CTRL;
	nlh->nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK;
	nlh->nlmsg_seq = 1;
	gh->cmd = CTRL_CMD_GETFAMILY;
	gh->version = 1;
	if (nla_put(nlh, CTRL_ATTR_FAMILY_NAME, DRM_RAS_FAMILY, strlen(DRM_RAS_FAMILY) + 1) < 0)
		return ENOMEM;
	if (send(fd, nlh, nlh->nlmsg_len, 0) < 0)
		return errno;

	*fam = 0;
	if (group)
		*group = 0;
	for (;;) {
		struct nlmsghdr *h;

		n = recv(fd, rspbuf, sizeof(rspbuf), 0);
		if (n < 0)
			return errno == EAGAIN ? ETIMEDOUT : errno;
		for (h = (struct nlmsghdr *)rspbuf; NLMSG_OK(h, (size_t)n); h = NLMSG_NEXT(h, n)) {
			if (h->nlmsg_type == NLMSG_ERROR) {
				struct nlmsgerr *e = NLMSG_DATA(h);

				if (e->error)
					return e->error < 0 ? -e->error : (int)e->error;
				return *fam ? 0 : ENOENT;
			}
			if (h->nlmsg_type != GENL_ID_CTRL)
				continue;
			size_t left = h->nlmsg_len - NLMSG_LENGTH(GENL_HDRLEN);
			struct nlattr *a = (struct nlattr *)((uint8_t *)NLMSG_DATA(h) + GENL_HDRLEN);

			while (left >= NLA_HDRLEN && a->nla_len >= NLA_HDRLEN && a->nla_len <= left) {
				if (a->nla_type == CTRL_ATTR_FAMILY_ID &&
				    a->nla_len >= NLA_HDRLEN + sizeof(uint16_t))
					memcpy(fam, (uint8_t *)a + NLA_HDRLEN, sizeof(*fam));
				if (group && a->nla_type == CTRL_ATTR_MCAST_GROUPS) {
					size_t gl = a->nla_len - NLA_HDRLEN;
					struct nlattr *g = (struct nlattr *)((uint8_t *)a + NLA_HDRLEN);

					while (gl >= NLA_HDRLEN && g->nla_len >= NLA_HDRLEN && g->nla_len <= gl) {
						size_t il = g->nla_len - NLA_HDRLEN;
						struct nlattr *it = (struct nlattr *)((uint8_t *)g + NLA_HDRLEN);
						const char *name = NULL;
						uint32_t id = 0;

						while (il >= NLA_HDRLEN && it->nla_len >= NLA_HDRLEN &&
						       it->nla_len <= il) {
							if (it->nla_type == CTRL_ATTR_MCAST_GRP_NAME)
								name = (const char *)((uint8_t *)it + NLA_HDRLEN);
							else if (it->nla_type == CTRL_ATTR_MCAST_GRP_ID &&
								 it->nla_len >= NLA_HDRLEN + sizeof(id))
								memcpy(&id, (uint8_t *)it + NLA_HDRLEN, sizeof(id));
							size_t step = NLA_ALIGN(it->nla_len);

							if (step > il)
								break;
							il -= step;
							it = (struct nlattr *)((uint8_t *)it + step);
						}
						if (name && strcmp(name, DRM_RAS_GROUP) == 0)
							*group = id;
						size_t step = NLA_ALIGN(g->nla_len);

						if (step > gl)
							break;
						gl -= step;
						g = (struct nlattr *)((uint8_t *)g + step);
					}
				}
				size_t step = NLA_ALIGN(a->nla_len);

				if (step > left)
					break;
				left -= step;
				a = (struct nlattr *)((uint8_t *)a + step);
			}
		}
	}
}

/* Dump list-nodes. 0 is an empty or full list. A positive errno is the refusal. */
static int list_nodes(void)
{
	uint8_t reqbuf[128];
	uint8_t rspbuf[8192];
	struct nlmsghdr *nlh = (struct nlmsghdr *)reqbuf;
	struct genlmsghdr *gh = (struct genlmsghdr *)NLMSG_DATA(nlh);
	uint16_t fam = 0;
	int fd, rc;
	ssize_t n;

	fd = nl_open();
	if (fd < 0)
		return -fd;
	rc = resolve_family(fd, &fam, NULL);
	if (rc) {
		close(fd);
		return rc;
	}
	memset(reqbuf, 0, sizeof(reqbuf));
	nlh->nlmsg_len = NLMSG_LENGTH(GENL_HDRLEN);
	nlh->nlmsg_type = fam;
	nlh->nlmsg_flags = NLM_F_REQUEST | NLM_F_DUMP;
	nlh->nlmsg_seq = 2;
	gh->cmd = DRM_RAS_LIST_NODES;
	gh->version = 1;
	if (send(fd, nlh, nlh->nlmsg_len, 0) < 0) {
		rc = errno;
		close(fd);
		return rc;
	}
	for (;;) {
		struct nlmsghdr *h;

		n = recv(fd, rspbuf, sizeof(rspbuf), 0);
		if (n < 0) {
			rc = errno == EAGAIN ? ETIMEDOUT : errno;
			close(fd);
			return rc;
		}
		for (h = (struct nlmsghdr *)rspbuf; NLMSG_OK(h, (size_t)n); h = NLMSG_NEXT(h, n)) {
			if (h->nlmsg_type == NLMSG_ERROR) {
				struct nlmsgerr *e = NLMSG_DATA(h);

				close(fd);
				if (!e->error)
					return 0;
				return e->error < 0 ? -e->error : (int)e->error;
			}
			if (h->nlmsg_type == NLMSG_DONE) {
				int code = 0;

				if (h->nlmsg_len >= NLMSG_LENGTH(sizeof(code)))
					memcpy(&code, NLMSG_DATA(h), sizeof(code));
				close(fd);
				if (code < 0)
					return -code;
				return 0;
			}
		}
	}
}

static int join_report(void)
{
	uint16_t fam = 0;
	uint32_t group = 0;
	int fd, rc, id;

	fd = nl_open();
	if (fd < 0)
		return -fd;
	rc = resolve_family(fd, &fam, &group);
	if (rc) {
		close(fd);
		return rc;
	}
	if (!group) {
		close(fd);
		return ENOENT;
	}
	id = (int)group;
	if (setsockopt(fd, SOL_NETLINK, NETLINK_ADD_MEMBERSHIP, &id, sizeof(id)) < 0)
		rc = errno;
	close(fd);
	return rc;
}

static int write_file(const char *path, const char *text)
{
	size_t len = strlen(text);
	ssize_t n;
	int fd, err;

	fd = open(path, O_WRONLY);
	if (fd < 0)
		return errno;
	n = write(fd, text, len);
	err = 0;
	if (n < 0)
		err = errno;
	else if ((size_t)n != len)
		err = EIO;
	if (close(fd) < 0 && !err)
		err = errno;
	return err;
}

/* Run fn in a child. new_user maps the child to root in a fresh user
 * namespace (the same shape as unshare -U -r) before new_net. drop
 * switches to uid 65534 with no groups. *err is the probe result.
 * Return 0 when the probe ran, or a positive errno when setup failed.
 */
static int child_call(int new_user, int new_net, int drop, int (*fn)(void), int *err)
{
	int to_child[2] = { -1, -1 };
	int to_parent[2] = { -1, -1 };
	struct probe pr;
	pid_t pid;
	ssize_t n;
	int rc = 0;

	*err = EIO;
	if (pipe(to_child) < 0 || pipe(to_parent) < 0) {
		rc = errno;
		goto out;
	}
	pid = fork();
	if (pid < 0) {
		rc = errno;
		goto out;
	}
	if (pid == 0) {
		gid_t unused = 0;
		uint8_t go = 0;

		close(to_child[1]);
		close(to_parent[0]);
		pr.setup = 0;
		pr.err = 0;
		if (new_user) {
			uint8_t phase = 0;

			if (unshare(CLONE_NEWUSER) < 0) {
				pr.setup = errno;
				phase = 1;
			}
			if (write(to_parent[1], &phase, 1) != 1)
				pr.setup = pr.setup ? pr.setup : (errno ? errno : EIO);
			if (!pr.setup && read(to_child[0], &go, 1) != 1)
				pr.setup = errno ? errno : EIO;
		}
		if (!pr.setup && new_net && unshare(CLONE_NEWNET) < 0)
			pr.setup = errno;
		if (!pr.setup && drop) {
			if (setgroups(0, &unused) != 0 ||
			    setresgid(65534, 65534, 65534) != 0 ||
			    setresuid(65534, 65534, 65534) != 0)
				pr.setup = errno;
		}
		if (!pr.setup)
			pr.err = fn();
		n = write(to_parent[1], &pr, sizeof(pr));
		_exit(n == (ssize_t)sizeof(pr) ? 0 : 1);
	}

	close(to_child[0]);
	to_child[0] = -1;
	close(to_parent[1]);
	to_parent[1] = -1;
	if (new_user) {
		uint8_t ready = 1;
		char path[64];

		if (read(to_parent[0], &ready, 1) != 1) {
			rc = errno ? errno : EIO;
			kill(pid, SIGKILL);
			goto reap;
		}
		if (ready != 0)
			goto read_probe;
		snprintf(path, sizeof(path), "/proc/%d/setgroups", pid);
		rc = write_file(path, "deny");
		if (!rc) {
			char map[64];

			snprintf(path, sizeof(path), "/proc/%d/uid_map", pid);
			snprintf(map, sizeof(map), "0 %u 1\n", geteuid());
			rc = write_file(path, map);
		}
		if (!rc) {
			char map[64];

			snprintf(path, sizeof(path), "/proc/%d/gid_map", pid);
			snprintf(map, sizeof(map), "0 %u 1\n", getegid());
			rc = write_file(path, map);
		}
		if (!rc && write(to_child[1], &ready, 1) != 1)
			rc = errno ? errno : EIO;
		if (rc) {
			kill(pid, SIGKILL);
			goto reap;
		}
	}
read_probe:
	n = read(to_parent[0], &pr, sizeof(pr));
	if (n != (ssize_t)sizeof(pr))
		rc = errno ? errno : EIO;
	else if (pr.setup)
		rc = pr.setup;
	else
		*err = pr.err;
reap:
	close(to_child[1]);
	to_child[1] = -1;
	close(to_parent[0]);
	to_parent[0] = -1;
	while (waitpid(pid, NULL, 0) < 0 && errno == EINTR)
		;
	return rc;
out:
	if (to_child[0] >= 0)
		close(to_child[0]);
	if (to_child[1] >= 0)
		close(to_child[1]);
	if (to_parent[0] >= 0)
		close(to_parent[0]);
	if (to_parent[1] >= 0)
		close(to_parent[1]);
	return rc;
}

static const char *ename(int err, char *buf, size_t len)
{
	switch (err) {
	case 0:
		return "ok";
	case EPERM:
		return "EPERM";
	case ENOENT:
		return "ENOENT";
	case EINVAL:
		return "EINVAL";
	case EOPNOTSUPP:
		return "EOPNOTSUPP";
	case ETIMEDOUT:
		return "ETIMEDOUT";
	case EBUSY:
		return "EBUSY";
	case EIO:
		return "EIO";
	default:
		snprintf(buf, len, "%d", err);
		return buf;
	}
}

static void report(const char *what, int err, int want, bool observe, int *failed)
{
	char buf[32];
	const char *got = ename(err, buf, sizeof(buf));

	printf("drm-ras: %s %s\n", what, got);
	if (!observe && err != want) {
		printf("drm-ras: FAIL %s\n", what);
		*failed = 1;
	}
}

int main(int argc, char **argv)
{
	bool observe = false;
	int failed = 0;
	int err, setup;

	if (argc == 2 && strcmp(argv[1], "--observe") == 0)
		observe = true;
	else if (argc != 1) {
		fprintf(stderr, "usage: drm-ras-netns-test [--observe]\n");
		return 2;
	}

	err = list_nodes();
	report("init-net list-nodes", err, 0, observe, &failed);
	err = join_report();
	report("init-net error-report", err, 0, observe, &failed);
	setup = child_call(0, 1, 0, list_nodes, &err);
	if (setup)
		report("non-init list-nodes", setup, 0, observe, &failed);
	else
		report("non-init list-nodes", err, EPERM, observe, &failed);
	setup = child_call(1, 1, 0, list_nodes, &err);
	if (setup)
		report("unshare -U -r -n list-nodes", setup, 0, observe, &failed);
	else
		report("unshare -U -r -n list-nodes", err, EPERM, observe, &failed);
	setup = child_call(0, 0, 1, join_report, &err);
	if (setup)
		report("unpriv error-report", setup, 0, observe, &failed);
	else
		report("unpriv error-report", err, EPERM, observe, &failed);

	fflush(stdout);
	return failed ? 1 : 0;
}
