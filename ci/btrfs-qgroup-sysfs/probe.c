#define _GNU_SOURCE

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/btrfs.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/*
 * One task turns quota off and on. Another reads qgroups/0_<id>/referenced
 * the whole time. The guest delays kobject release, so the unpatched
 * kfree of a qgroup happens before qgroup_release().
 */

#define CYCLES 4
#define RELEASE_WAIT 15
#define MAX_PATHS 8
#define PATH_LEN 128

struct state {
	unsigned int stop;
	unsigned int error;
	unsigned int cycles;
	unsigned int paths;
	unsigned long reads;
	unsigned long reads_at_start;
	unsigned long id;
	unsigned long path_id[MAX_PATHS];
	unsigned long long referenced;
	long long ms;
	char path[MAX_PATHS][PATH_LEN];
	char err[160];
};

static struct state *st;
static int rootfd = -1;

static int fail_probe(const char *msg)
{
	printf("btrfs-qgroup-sysfs: error %s errno=%d\n", msg, errno);
	printf("btrfs-qgroup-sysfs: probe 1 checks failed\n");
	fflush(stdout);
	return 1;
}

static void set_err(const char *msg)
{
	if (__atomic_exchange_n(&st->error, 1, __ATOMIC_ACQ_REL))
		return;
	snprintf(st->err, sizeof(st->err), "%s", msg);
	__atomic_store_n(&st->stop, 1, __ATOMIC_RELEASE);
}

static long long nsec_now(void)
{
	struct timespec ts;

	if (clock_gettime(CLOCK_MONOTONIC, &ts) < 0)
		return 0;
	return (long long)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

static void sleep_sec(unsigned int n)
{
	while (n > 0)
		n = sleep(n);
}

static void sleep_ms(unsigned int ms)
{
	struct timespec ts;

	ts.tv_sec = ms / 1000;
	ts.tv_nsec = (long)(ms % 1000) * 1000000L;
	while (nanosleep(&ts, &ts) < 0 && errno == EINTR)
		;
}

static int wait_dev(void)
{
	int i;

	for (i = 0; i < 50; i++) {
		if (access("/dev/vda", F_OK) == 0)
			return 0;
		sleep_ms(100);
	}
	return -1;
}

static int quota_ctl(__u64 cmd)
{
	struct btrfs_ioctl_quota_ctl_args args;

	memset(&args, 0, sizeof(args));
	args.cmd = cmd;
	if (ioctl(rootfd, BTRFS_IOC_QUOTA_CTL, &args) < 0)
		return -1;
	return 0;
}

static int subvol_create(const char *name)
{
	static struct btrfs_ioctl_vol_args args;

	memset(&args, 0, sizeof(args));
	if (snprintf(args.name, sizeof(args.name), "%s", name) >= (int)sizeof(args.name))
		return -1;
	if (ioctl(rootfd, BTRFS_IOC_SUBVOL_CREATE, &args) < 0)
		return -1;
	return 0;
}

static int parse_u64(const char *text, unsigned long long *out)
{
	char *end;
	unsigned long long value;

	if (text[0] < '0' || text[0] > '9')
		return -1;
	errno = 0;
	value = strtoull(text, &end, 10);
	if (errno != 0 || end == text)
		return -1;
	if (*end != '\0' && *end != '\n')
		return -1;
	*out = value;
	return 0;
}

static int read_referenced(const char *path, unsigned long long *value)
{
	char buf[64];
	ssize_t n;
	int fd;

	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return -1;
	n = read(fd, buf, sizeof(buf) - 1);
	close(fd);
	if (n <= 0)
		return -1;
	buf[n] = 0;
	return parse_u64(buf, value);
}

static int add_path(const char *qdir, const char *name, unsigned long id)
{
	unsigned int n = st->paths;
	int wrote;

	if (n >= MAX_PATHS)
		return 0;
	wrote = snprintf(st->path[n], PATH_LEN, "%s/%s/referenced", qdir, name);
	if (wrote < 0 || wrote >= PATH_LEN)
		return -1;
	st->path_id[n] = id;
	st->paths = n + 1;
	return 0;
}

static int collect_paths(void)
{
	DIR *root;
	struct dirent *fs;

	st->paths = 0;
	root = opendir("/sys/fs/btrfs");
	if (root == NULL)
		return -1;
	while ((fs = readdir(root)) != NULL) {
		char qdir[160];
		DIR *qg;
		struct dirent *qe;

		if (fs->d_name[0] == '.')
			continue;
		if (snprintf(qdir, sizeof(qdir), "/sys/fs/btrfs/%s/qgroups",
					 fs->d_name) >= (int)sizeof(qdir))
			continue;
		qg = opendir(qdir);
		if (qg == NULL)
			continue;
		while ((qe = readdir(qg)) != NULL) {
			char *end;
			unsigned long id;

			if (strncmp(qe->d_name, "0_", 2) != 0)
				continue;
			errno = 0;
			id = strtoul(qe->d_name + 2, &end, 10);
			if (errno != 0 || end == qe->d_name + 2 || *end != '\0')
				continue;
			if (add_path(qdir, qe->d_name, id) < 0) {
				closedir(qg);
				closedir(root);
				return -1;
			}
		}
		closedir(qg);
	}
	closedir(root);
	return 0;
}

static unsigned int count_live(unsigned long long *value, unsigned long *id)
{
	unsigned int i;
	unsigned int n = 0;

	for (i = 0; i < st->paths; i++) {
		unsigned long long got;

		if (read_referenced(st->path[i], &got) < 0)
			continue;
		if (value != NULL && id != NULL && (n == 0 || st->path_id[i] < *id)) {
			*id = st->path_id[i];
			*value = got;
		}
		n++;
	}
	return n;
}

static int wait_live(int want_some, unsigned long long *value, unsigned long *id)
{
	long long start = nsec_now();

	for (;;) {
		unsigned int n = count_live(value, id);

		if (want_some && n > 0)
			return 0;
		if (!want_some && n == 0)
			return 0;
		if (nsec_now() - start > 5000000000LL)
			return -1;
	}
}

static int wait_reads(unsigned long mark)
{
	long long start = nsec_now();

	while (__atomic_load_n(&st->reads, __ATOMIC_RELAXED) == mark) {
		if (__atomic_load_n(&st->stop, __ATOMIC_ACQUIRE))
			return -1;
		if (nsec_now() - start > 5000000000LL)
			return -1;
	}
	return 0;
}

static void reader(void)
{
	while (!__atomic_load_n(&st->stop, __ATOMIC_ACQUIRE)) {
		unsigned int i;
		unsigned int got = 0;

		for (i = 0; i < st->paths; i++) {
			unsigned long long value;

			if (read_referenced(st->path[i], &value) == 0)
				got++;
		}
		if (got)
			__atomic_fetch_add(&st->reads, got, __ATOMIC_RELAXED);
	}
	_exit(0);
}

static void toggler(void)
{
	unsigned int cycle;
	long long start = nsec_now();

	__atomic_store_n(&st->reads_at_start,
					 __atomic_load_n(&st->reads, __ATOMIC_RELAXED),
					 __ATOMIC_RELAXED);
	for (cycle = 1; cycle <= CYCLES; cycle++) {
		unsigned long mark;
		unsigned long id = 0;
		unsigned long long value = 0;

		if (__atomic_load_n(&st->stop, __ATOMIC_ACQUIRE))
			break;
		mark = __atomic_load_n(&st->reads, __ATOMIC_RELAXED);
		if (wait_reads(mark) < 0) {
			set_err("reader did not overlap a quota cycle");
			_exit(0);
		}
		if (quota_ctl(BTRFS_QUOTA_CTL_DISABLE) < 0) {
			set_err("quota disable failed");
			_exit(0);
		}
		if (wait_live(0, NULL, NULL) < 0) {
			set_err("qgroup sysfs files stayed after disable");
			_exit(0);
		}
		if (quota_ctl(BTRFS_QUOTA_CTL_ENABLE) < 0) {
			set_err("quota enable failed");
			_exit(0);
		}
		if (wait_live(1, &value, &id) < 0) {
			set_err("qgroup sysfs files did not return");
			_exit(0);
		}
		st->id = id;
		st->referenced = value;
		__atomic_store_n(&st->cycles, cycle, __ATOMIC_RELEASE);
	}
	st->ms = (nsec_now() - start) / 1000000LL;
	__atomic_store_n(&st->stop, 1, __ATOMIC_RELEASE);
	_exit(0);
}

static int reap(pid_t pid)
{
	int status;

	if (pid <= 0)
		return -1;
	for (;;) {
		if (waitpid(pid, &status, 0) < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		break;
	}
	if (!WIFEXITED(status) || WEXITSTATUS(status) != 0)
		return -1;
	return 0;
}

static int write_page(const char *path)
{
	char buf[4096];
	int fd;
	ssize_t n;

	memset(buf, 'q', sizeof(buf));
	fd = open(path, O_CREAT | O_WRONLY | O_TRUNC | O_CLOEXEC, 0644);
	if (fd < 0)
		return -1;
	n = write(fd, buf, sizeof(buf));
	close(fd);
	if (n != (ssize_t)sizeof(buf))
		return -1;
	return 0;
}

int main(void)
{
	pid_t reader_pid = -1;
	pid_t toggler_pid = -1;
	unsigned long reads;
	unsigned long start_reads;
	unsigned long span;
	long long begin;
	int ready = 0;

	setvbuf(stdout, NULL, _IOLBF, 0);
	st = mmap(NULL, sizeof(*st), PROT_READ | PROT_WRITE,
			  MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	if (st == MAP_FAILED)
		return fail_probe("mmap");
	memset(st, 0, sizeof(*st));
	mkdir("/mnt", 0755);
	if (wait_dev() < 0)
		return fail_probe("no /dev/vda");
	if (mount("/dev/vda", "/mnt", "btrfs", 0, NULL) < 0)
		return fail_probe("mount");
	rootfd = open("/mnt", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (rootfd < 0)
		return fail_probe("open mount");
	if (quota_ctl(BTRFS_QUOTA_CTL_ENABLE) < 0)
		return fail_probe("quota enable");
	if (subvol_create("s0") < 0)
		return fail_probe("subvolume s0");
	if (subvol_create("s1") < 0)
		return fail_probe("subvolume s1");
	if (write_page("/mnt/s0/data") < 0)
		return fail_probe("write data");
	begin = nsec_now();
	for (;;) {
		if (collect_paths() < 0)
			return fail_probe("scan qgroups");
		if (st->paths >= 1)
			ready = 1;
		if (st->paths >= 3)
			break;
		if (ready && nsec_now() - begin > 2000000000LL)
			break;
		if (nsec_now() - begin > 2000000000LL)
			break;
		sleep_ms(20);
	}
	if (!ready || st->paths < 1)
		return fail_probe("no qgroup sysfs file");
	reader_pid = fork();
	if (reader_pid < 0)
		return fail_probe("fork reader");
	if (reader_pid == 0)
		reader();
	toggler_pid = fork();
	if (toggler_pid < 0) {
		set_err("fork toggler");
		reap(reader_pid);
		return fail_probe(st->err);
	}
	if (toggler_pid == 0)
		toggler();
	if (reap(toggler_pid) < 0 || reap(reader_pid) < 0)
		return fail_probe("child exited");
	if (st->error)
		return fail_probe(st->err[0] ? st->err : "race failed");
	reads = __atomic_load_n(&st->reads, __ATOMIC_RELAXED);
	start_reads = st->reads_at_start;
	if (reads < start_reads || st->cycles != CYCLES)
		return fail_probe("race did not finish");
	span = reads - start_reads;
	if (span < CYCLES || st->ms < 1 || st->id == 0 || st->paths < 1)
		return fail_probe("race counters are short");
	printf("btrfs-qgroup-sysfs: result cycles=%u reads=%lu span=%lu ms=%lld id=%lu referenced=%llu paths=%u\n",
		   st->cycles, reads, span, st->ms, st->id, st->referenced, st->paths);
	printf("btrfs-qgroup-sysfs: probe 0 checks failed\n");
	fflush(stdout);
	sleep_sec(RELEASE_WAIT);
	return 0;
}
