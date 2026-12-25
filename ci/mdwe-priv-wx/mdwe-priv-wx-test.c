// SPDX-License-Identifier: GPL-2.0-only
/*
 * Guest probe for patch 0081:
 *  - PR_SET_MDWE memfd F_SEAL_WRITE enforcement (bug 219227)
 *  - Absence of regular-file MAP_DENYWRITE DoS
 *  - kernel.yama.mdwe_privileged automatic MDWE on privileged execve(2)
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/capability.h>
#include <linux/falloc.h>
#include <linux/memfd.h>
#include <linux/prctl.h>
#include <linux/userfaultfd.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <unistd.h>

#ifndef PR_SET_MDWE
#define PR_SET_MDWE 65
#define PR_MDWE_REFUSE_EXEC_GAIN (1UL << 0)
#define PR_MDWE_NO_INHERIT (1UL << 1)
#endif
#ifndef PR_GET_MDWE
#define PR_GET_MDWE 66
#endif

static const char *err_tag(int err)
{
	switch (err) {
	case 0:
		return "ok";
	case EACCES:
		return "EACCES";
	case EPERM:
		return "EPERM";
	case EINVAL:
		return "EINVAL";
	case EBUSY:
		return "EBUSY";
	default:
		return strerror(err);
	}
}

static int try_anon_wx(void)
{
	size_t pgsz = (size_t)sysconf(_SC_PAGESIZE);
	void *p;

	errno = 0;
	p = mmap(NULL, pgsz, PROT_WRITE | PROT_EXEC,
		 MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (p == MAP_FAILED)
		return errno;
	munmap(p, pgsz);
	return 0;
}

static int try_memfd_rx(int map_flags, int *saw_mutated)
{
	size_t pgsz = (size_t)sysconf(_SC_PAGESIZE);
	unsigned char b1 = 0x90, b2 = 0xc3;
	volatile unsigned char *p;
	int fd, err = 0;

	if (saw_mutated)
		*saw_mutated = 0;

	fd = (int)syscall(SYS_memfd_create, "mdwe-probe", 0U);
	if (fd < 0)
		return errno;

	if (write(fd, &b1, 1) != 1) {
		err = errno;
		close(fd);
		return err;
	}

	errno = 0;
	p = mmap(NULL, pgsz, PROT_READ | PROT_EXEC, map_flags, fd, 0);
	if (p == MAP_FAILED) {
		err = errno;
		close(fd);
		return err;
	}

	if (pwrite(fd, &b2, 1, 0) == 1 && p[0] == b2) {
		if (saw_mutated)
			*saw_mutated = 1;
	}

	munmap((void *)p, pgsz);
	close(fd);
	return 0;
}

static int cmd_mdwe_memfd_unsealed(void)
{
	int err_shared, err_priv;
	int mut_shared = 0, mut_priv = 0;

	if (prctl(PR_SET_MDWE, PR_MDWE_REFUSE_EXEC_GAIN, 0L, 0L, 0L) != 0) {
		fprintf(stderr, "prctl(PR_SET_MDWE) failed: %s\n",
			strerror(errno));
		return 1;
	}

	err_shared = try_memfd_rx(MAP_SHARED, &mut_shared);
	err_priv = try_memfd_rx(MAP_PRIVATE, &mut_priv);
	printf("mdwe-memfd-unsealed shared=%s mut_shared=%d private=%s mut_private=%d\n",
	       err_tag(err_shared), mut_shared, err_tag(err_priv), mut_priv);
	return 0;
}

struct uffd_ctx {
	int fd;
	void *buf;
	ssize_t ret;
	int err;
};

static void *uffd_writer_thread(void *arg)
{
	struct uffd_ctx *ctx = arg;

	errno = 0;
	ctx->ret = pwrite(ctx->fd, ctx->buf, 16, 0);
	ctx->err = errno;
	return NULL;
}

/*
 * Reproducer for /proc/self/fd O_RDONLY reopen + parked userfaultfd pwrite
 * against an unsealed memfd under MDWE.
 */
static int cmd_mdwe_memfd_procfs_uffd(void)
{
	size_t pgsz = (size_t)sysconf(_SC_PAGESIZE);
	char path[64], init_buf[16];
	unsigned char *src;
	volatile unsigned char *rx;
	struct uffdio_api api = { .api = UFFD_API };
	struct uffdio_register reg;
	struct uffdio_copy cp;
	struct uffd_ctx ctx;
	pthread_t thr;
	int fd, ro, uffd;
	int rx_err = 0, mutated = 0;

	if (prctl(PR_SET_MDWE, PR_MDWE_REFUSE_EXEC_GAIN, 0L, 0L, 0L) != 0) {
		fprintf(stderr, "prctl(PR_SET_MDWE) failed: %s\n",
			strerror(errno));
		return 1;
	}

	fd = (int)syscall(SYS_memfd_create, "mdwe-procfs", 0U);
	if (fd < 0) {
		fprintf(stderr, "memfd_create failed: %s\n", strerror(errno));
		return 1;
	}
	memset(init_buf, 'A', sizeof(init_buf));
	if (write(fd, init_buf, sizeof(init_buf)) != (ssize_t)sizeof(init_buf)) {
		fprintf(stderr, "write failed: %s\n", strerror(errno));
		close(fd);
		return 1;
	}

	snprintf(path, sizeof(path), "/proc/self/fd/%d", fd);
	ro = open(path, O_RDONLY);
	if (ro < 0) {
		fprintf(stderr, "open(%s) failed: %s\n", path, strerror(errno));
		close(fd);
		return 1;
	}

	ctx.fd = fd;
	ctx.ret = -1;
	ctx.err = 0;
	ctx.buf = mmap(NULL, pgsz, PROT_READ | PROT_WRITE,
		       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	src = malloc(pgsz);
	if (ctx.buf == MAP_FAILED || !src) {
		fprintf(stderr, "alloc failed\n");
		return 1;
	}
	memset(src, 'Z', pgsz);

	uffd = (int)syscall(SYS_userfaultfd, O_CLOEXEC);
	if (uffd < 0) {
		fprintf(stderr, "userfaultfd failed: %s\n", strerror(errno));
		return 1;
	}
	if (ioctl(uffd, UFFDIO_API, &api) != 0) {
		fprintf(stderr, "UFFDIO_API failed: %s\n", strerror(errno));
		return 1;
	}
	memset(&reg, 0, sizeof(reg));
	reg.range.start = (unsigned long)ctx.buf;
	reg.range.len = pgsz;
	reg.mode = UFFDIO_REGISTER_MODE_MISSING;
	if (ioctl(uffd, UFFDIO_REGISTER, &reg) != 0) {
		fprintf(stderr, "UFFDIO_REGISTER failed: %s\n",
			strerror(errno));
		return 1;
	}

	if (pthread_create(&thr, NULL, uffd_writer_thread, &ctx) != 0) {
		fprintf(stderr, "pthread_create failed\n");
		return 1;
	}
	usleep(200000);

	errno = 0;
	rx = mmap(NULL, pgsz, PROT_READ | PROT_EXEC, MAP_SHARED, ro, 0);
	if (rx == MAP_FAILED)
		rx_err = errno;

	memset(&cp, 0, sizeof(cp));
	cp.dst = (unsigned long)ctx.buf;
	cp.src = (unsigned long)src;
	cp.len = pgsz;
	if (ioctl(uffd, UFFDIO_COPY, &cp) != 0) {
		fprintf(stderr, "UFFDIO_COPY failed: %s\n", strerror(errno));
		return 1;
	}
	pthread_join(thr, NULL);

	if (rx != MAP_FAILED) {
		if (rx[0] == 'Z')
			mutated = 1;
		munmap((void *)rx, pgsz);
	}

	close(uffd);
	munmap(ctx.buf, pgsz);
	free(src);
	close(ro);
	close(fd);

	printf("mdwe-memfd-procfs-uffd reopen_rx=%s mutated=%d\n",
	       err_tag(rx_err), mutated);
	return 0;
}

static int cmd_mdwe_memfd_future_write(void)
{
	size_t pgsz = (size_t)sysconf(_SC_PAGESIZE);
	unsigned char b1 = 0x90;
	void *rw, *rx;
	int fd, rx_err = 0;

	if (prctl(PR_SET_MDWE, PR_MDWE_REFUSE_EXEC_GAIN, 0L, 0L, 0L) != 0) {
		fprintf(stderr, "prctl(PR_SET_MDWE) failed: %s\n",
			strerror(errno));
		return 1;
	}

	fd = (int)syscall(SYS_memfd_create, "mdwe-fwrite", MFD_ALLOW_SEALING);
	if (fd < 0 || write(fd, &b1, 1) != 1) {
		fprintf(stderr, "setup failed: %s\n", strerror(errno));
		if (fd >= 0)
			close(fd);
		return 1;
	}

	rw = mmap(NULL, pgsz, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (rw == MAP_FAILED) {
		fprintf(stderr, "rw mmap failed: %s\n", strerror(errno));
		close(fd);
		return 1;
	}

	if (fcntl(fd, F_ADD_SEALS, F_SEAL_FUTURE_WRITE) != 0) {
		fprintf(stderr, "F_SEAL_FUTURE_WRITE failed: %s\n",
			strerror(errno));
		munmap(rw, pgsz);
		close(fd);
		return 1;
	}

	errno = 0;
	rx = mmap(NULL, pgsz, PROT_READ | PROT_EXEC, MAP_SHARED, fd, 0);
	if (rx == MAP_FAILED) {
		rx_err = errno;
	} else {
		munmap(rx, pgsz);
	}

	munmap(rw, pgsz);
	close(fd);
	printf("mdwe-memfd-future-write rx=%s\n", err_tag(rx_err));
	return 0;
}

static int cmd_mdwe_memfd_sealed(void)
{
	size_t pgsz = (size_t)sysconf(_SC_PAGESIZE);
	unsigned char b1 = 0x90, b2 = 0xc3;
	volatile unsigned char *p;
	void *rw;
	int fd, mmap_err = 0, write_err = 0, rw_err = 0;
	int punch_err = 0, trunc_err = 0;

	if (prctl(PR_SET_MDWE, PR_MDWE_REFUSE_EXEC_GAIN, 0L, 0L, 0L) != 0) {
		fprintf(stderr, "prctl(PR_SET_MDWE) failed: %s\n",
			strerror(errno));
		return 1;
	}

	fd = (int)syscall(SYS_memfd_create, "mdwe-sealed", MFD_ALLOW_SEALING);
	if (fd < 0) {
		fprintf(stderr, "memfd_create failed: %s\n", strerror(errno));
		return 1;
	}
	if (write(fd, &b1, 1) != 1 ||
	    fcntl(fd, F_ADD_SEALS,
		  F_SEAL_WRITE | F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL) != 0) {
		fprintf(stderr, "seal setup failed: %s\n", strerror(errno));
		close(fd);
		return 1;
	}

	errno = 0;
	p = mmap(NULL, pgsz, PROT_READ | PROT_EXEC, MAP_SHARED, fd, 0);
	if (p == MAP_FAILED) {
		mmap_err = errno;
	} else {
		errno = 0;
		if (pwrite(fd, &b2, 1, 0) < 0)
			write_err = errno;

		errno = 0;
		rw = mmap(NULL, pgsz, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
		if (rw == MAP_FAILED)
			rw_err = errno;
		else
			munmap(rw, pgsz);

		errno = 0;
		if (fallocate(fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE,
			      0, (off_t)pgsz) < 0)
			punch_err = errno;

		errno = 0;
		if (ftruncate(fd, 0) < 0)
			trunc_err = errno;

		munmap((void *)p, pgsz);
	}
	close(fd);

	printf("mdwe-memfd-sealed mmap=%s write=%s rw_mmap=%s punch=%s trunc=%s\n",
	       err_tag(mmap_err), err_tag(write_err), err_tag(rw_err),
	       err_tag(punch_err), err_tag(trunc_err));
	return 0;
}

/*
 * Unprivileged uid 1000 sets MDWE and maps a root-owned 0644 regular file
 * PROT_READ|PROT_EXEC; root's write() must still succeed (no MAP_DENYWRITE DoS).
 */
static int cmd_mdwe_regfile_no_dos(const char *path)
{
	size_t pgsz = (size_t)sysconf(_SC_PAGESIZE);
	int p2c[2], c2p[2];
	int fd, root_write_err = 0, child_rx_err = 0;
	char sig = 0;
	pid_t pid;

	fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
	if (fd < 0 || write(fd, "A", 1) != 1) {
		fprintf(stderr, "setup(%s) failed: %s\n", path,
			strerror(errno));
		if (fd >= 0)
			close(fd);
		return 1;
	}
	close(fd);

	if (pipe(p2c) != 0 || pipe(c2p) != 0) {
		fprintf(stderr, "pipe failed: %s\n", strerror(errno));
		unlink(path);
		return 1;
	}

	pid = fork();
	if (pid < 0) {
		fprintf(stderr, "fork failed: %s\n", strerror(errno));
		unlink(path);
		return 1;
	}
	if (pid == 0) {
		int ro;
		void *m;
		int err = 0;

		close(p2c[1]);
		close(c2p[0]);
		if (setgid(1000) != 0 || setuid(1000) != 0)
			_exit(1);
		if (prctl(PR_SET_MDWE, PR_MDWE_REFUSE_EXEC_GAIN, 0L, 0L, 0L) != 0)
			_exit(2);
		ro = open(path, O_RDONLY);
		if (ro < 0)
			_exit(3);
		errno = 0;
		m = mmap(NULL, pgsz, PROT_READ | PROT_EXEC, MAP_PRIVATE, ro, 0);
		if (m == MAP_FAILED)
			err = errno;
		if (write(c2p[1], &err, sizeof(err)) != (ssize_t)sizeof(err))
			_exit(4);
		if (read(p2c[0], &sig, 1) < 0)
			_exit(5);
		if (m != MAP_FAILED)
			munmap(m, pgsz);
		close(ro);
		_exit(0);
	}

	close(p2c[0]);
	close(c2p[1]);
	if (read(c2p[0], &child_rx_err, sizeof(child_rx_err)) !=
	    (ssize_t)sizeof(child_rx_err)) {
		fprintf(stderr, "child sync failed\n");
		kill(pid, SIGKILL);
		waitpid(pid, NULL, 0);
		unlink(path);
		return 1;
	}

	fd = open(path, O_WRONLY | O_APPEND);
	if (fd < 0) {
		root_write_err = errno;
	} else {
		errno = 0;
		if (write(fd, "B", 1) != 1)
			root_write_err = errno;
		close(fd);
	}

	if (write(p2c[1], "x", 1) != 1) {
		/* child already exited */
	}
	waitpid(pid, NULL, 0);
	close(p2c[1]);
	close(c2p[0]);
	unlink(path);

	printf("mdwe-regfile-no-dos uid1000_rx=%s root_write=%s\n",
	       err_tag(child_rx_err), err_tag(root_write_err));
	return 0;
}

static int cmd_no_mdwe_control(void)
{
	int mut = 0;
	int err = try_memfd_rx(MAP_SHARED, &mut);

	printf("no-mdwe-control mmap=%s mutated=%d\n", err_tag(err), mut);
	return 0;
}

static int cmd_check_exec_wx(const char *label)
{
	int mdwe = prctl(PR_GET_MDWE, 0L, 0L, 0L, 0L);
	int anon_err = try_anon_wx();
	int memfd_mut = 0;
	int memfd_err = try_memfd_rx(MAP_SHARED, &memfd_mut);
	int fork_err = -1;
	pid_t pid;

	pid = fork();
	if (pid < 0) {
		fprintf(stderr, "fork failed: %s\n", strerror(errno));
		return 1;
	}
	if (pid == 0) {
		int e = try_anon_wx();

		_exit(e == 0 ? 0 : (e == EACCES ? 2 : 3));
	} else {
		int st = 0;

		if (waitpid(pid, &st, 0) < 0 || !WIFEXITED(st))
			return 1;
		if (WEXITSTATUS(st) == 0)
			fork_err = 0;
		else if (WEXITSTATUS(st) == 2)
			fork_err = EACCES;
		else
			fork_err = EIO;
	}

	printf("exec-wx label=%s uid=%u euid=%u mdwe=%d anon_wx=%s memfd_rx=%s fork_wx=%s\n",
	       label, (unsigned int)getuid(), (unsigned int)geteuid(),
	       mdwe, err_tag(anon_err), err_tag(memfd_err), err_tag(fork_err));
	return 0;
}

static int cmd_explicit_mdwe_exec_unpriv(const char *bin, uid_t uid)
{
	char *const argv[] = { (char *)bin, "check-exec-wx", "explicit-unpriv", NULL };

	if (prctl(PR_SET_MDWE, PR_MDWE_REFUSE_EXEC_GAIN, 0L, 0L, 0L) != 0) {
		fprintf(stderr, "prctl(PR_SET_MDWE) failed: %s\n",
			strerror(errno));
		return 1;
	}
	if (setgid(uid) != 0 || setuid(uid) != 0) {
		fprintf(stderr, "drop privs failed: %s\n", strerror(errno));
		return 1;
	}
	execv(bin, argv);
	fprintf(stderr, "execv(%s) failed: %s\n", bin, strerror(errno));
	return 1;
}

static int cmd_set_fcap(const char *path)
{
	struct vfs_cap_data cap;

	memset(&cap, 0, sizeof(cap));
	cap.magic_etc = VFS_CAP_REVISION_2 | VFS_CAP_FLAGS_EFFECTIVE;
	cap.data[0].permitted = 1U << CAP_NET_RAW;
	cap.data[0].inheritable = 0;

	if (setxattr(path, "security.capability", &cap, sizeof(cap), 0) != 0) {
		fprintf(stderr, "setxattr(%s) failed: %s\n", path,
			strerror(errno));
		return 1;
	}
	return 0;
}

int main(int argc, char **argv)
{
	if (argc < 2) {
		fprintf(stderr, "usage: %s <subcommand> [args]\n", argv[0]);
		return 2;
	}
	if (strcmp(argv[1], "--selftest") == 0) {
		if (strcmp(err_tag(0), "ok") != 0 ||
		    strcmp(err_tag(EACCES), "EACCES") != 0 ||
		    strcmp(err_tag(EPERM), "EPERM") != 0)
			return 1;
		puts("ok mdwe-priv-wx selftest");
		return 0;
	}
	if (strcmp(argv[1], "mdwe-memfd-unsealed") == 0)
		return cmd_mdwe_memfd_unsealed();
	if (strcmp(argv[1], "mdwe-memfd-procfs-uffd") == 0)
		return cmd_mdwe_memfd_procfs_uffd();
	if (strcmp(argv[1], "mdwe-memfd-future-write") == 0)
		return cmd_mdwe_memfd_future_write();
	if (strcmp(argv[1], "mdwe-memfd-sealed") == 0)
		return cmd_mdwe_memfd_sealed();
	if (strcmp(argv[1], "mdwe-regfile-no-dos") == 0 && argc >= 3)
		return cmd_mdwe_regfile_no_dos(argv[2]);
	if (strcmp(argv[1], "no-mdwe-control") == 0)
		return cmd_no_mdwe_control();
	if (strcmp(argv[1], "check-exec-wx") == 0 && argc >= 3)
		return cmd_check_exec_wx(argv[2]);
	if (strcmp(argv[1], "explicit-mdwe-exec-unpriv") == 0 && argc >= 4)
		return cmd_explicit_mdwe_exec_unpriv(argv[2],
						     (uid_t)strtoul(argv[3], NULL, 10));
	if (strcmp(argv[1], "set-fcap") == 0 && argc >= 3)
		return cmd_set_fcap(argv[2]);

	fprintf(stderr, "unknown subcommand: %s\n", argv[1]);
	return 2;
}
