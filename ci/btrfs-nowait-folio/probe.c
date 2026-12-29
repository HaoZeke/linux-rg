#define _GNU_SOURCE

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/dm-ioctl.h>
#include <linux/fs.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/*
 * A buffered pread of one page on btrfs over dm-delay holds the folio
 * lock until the delayed read bio completes. A second task then calls
 * pwritev2 on that page with RWF_NOWAIT. The probe only reports what
 * happened. The host decides which kernel it was.
 *
 * The file is marked NOCOW while it is empty, and fallocate leaves the
 * prealloc inode flag set. A nowait buffered write to a plain COW file
 * returns EAGAIN before copy_one_range(), so it never reaches folio
 * preparation. Either flag lets that call run.
 */

#define PAGE_BYTES 4096
#define READ_DELAY_MS 3000
#define DM_NAME "rgdelay"
#define FILE_PATH "/mnt/nowait"

#define BYTE_ORIG 0xa1
#define BYTE_RACE 0xb2
#define BYTE_FOLLOW 0xc3

struct read_report {
	long long ms;
	long ret;
	int err;
	unsigned char byte;
};

struct dm_table {
	struct dm_ioctl io;
	struct dm_target_spec spec;
	char params[160];
};

static int dm_fd = -1;

static void sleep_ms(unsigned int ms)
{
	struct timespec ts;

	ts.tv_sec = ms / 1000;
	ts.tv_nsec = (long)(ms % 1000) * 1000000L;
	while (nanosleep(&ts, &ts) < 0 && errno == EINTR)
		;
}

static long long nsec_now(void)
{
	struct timespec ts;

	if (clock_gettime(CLOCK_MONOTONIC, &ts) < 0)
		return 0;
	return (long long)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

static int fail_probe(const char *msg)
{
	printf("btrfs-nowait-folio: error %s errno=%d\n", msg, errno);
	printf("btrfs-nowait-folio: probe 1 checks failed\n");
	fflush(stdout);
	return 1;
}

static void prep_ioctl(struct dm_ioctl *io, __u32 size, __u32 flags)
{
	memset(io, 0, sizeof(*io));
	io->version[0] = DM_VERSION_MAJOR;
	io->version[1] = DM_VERSION_MINOR;
	io->version[2] = DM_VERSION_PATCHLEVEL;
	io->data_size = size;
	io->flags = flags;
	snprintf(io->name, sizeof(io->name), "%s", DM_NAME);
}

static int dm_simple(unsigned long cmd, __u32 flags, struct dm_ioctl *io)
{
	prep_ioctl(io, sizeof(*io), flags);
	if (ioctl(dm_fd, cmd, io) < 0)
		return -1;
	return 0;
}

static int dm_load(unsigned long long sectors, unsigned int read_ms,
		   unsigned int write_ms)
{
	struct dm_table table;
	size_t params_len;
	int wrote;

	memset(&table, 0, sizeof(table));
	wrote = snprintf(table.params, sizeof(table.params),
			 "/dev/vda 0 %u /dev/vda 0 %u", read_ms, write_ms);
	if (wrote < 0 || (size_t)wrote >= sizeof(table.params))
		return -1;
	params_len = (size_t)wrote + 1;
	prep_ioctl(&table.io, (unsigned int)(sizeof(table.io) + sizeof(table.spec) + params_len), 0);
	table.io.data_start = sizeof(table.io);
	table.io.target_count = 1;
	table.spec.sector_start = 0;
	table.spec.length = sectors;
	table.spec.next = 0;
	snprintf(table.spec.target_type, sizeof(table.spec.target_type), "delay");
	if (ioctl(dm_fd, DM_TABLE_LOAD, &table) < 0)
		return -1;
	return 0;
}

static int dm_table_text(char *out, size_t outlen)
{
	struct dm_table table;
	size_t i;
	size_t j = 0;

	memset(&table, 0, sizeof(table));
	prep_ioctl(&table.io, sizeof(table), DM_STATUS_TABLE_FLAG);
	table.io.data_start = sizeof(table.io);
	if (ioctl(dm_fd, DM_TABLE_STATUS, &table) < 0)
		return -1;
	for (i = 0; i < sizeof(table) && j + 1 < outlen; i++) {
		unsigned char c = ((unsigned char *)&table)[i];

		if (c >= 32 && c < 127)
			out[j++] = (char)c;
		else if (c == 0 && j > 0 && out[j - 1] != ' ')
			out[j++] = ' ';
	}
	out[j] = '\0';
	return 0;
}

static int open_control(void)
{
	int i;

	for (i = 0; i < 50; i++) {
		dm_fd = open("/dev/mapper/control", O_RDWR | O_CLOEXEC);
		if (dm_fd >= 0)
			return 0;
		sleep_ms(100);
	}
	return -1;
}

static int device_sectors(unsigned long long *sectors)
{
	int fd;
	off_t bytes;

	fd = open("/dev/vda", O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return -1;
	bytes = lseek(fd, 0, SEEK_END);
	close(fd);
	if (bytes < 512)
		return -1;
	*sectors = (unsigned long long)bytes / 512ULL;
	return 0;
}

static int wait_block(char *path, size_t pathlen)
{
	int i;

	for (i = 0; i < 50; i++) {
		DIR *dir;
		struct dirent *ent;

		dir = opendir("/sys/block");
		if (!dir) {
			sleep_ms(100);
			continue;
		}
		while ((ent = readdir(dir)) != NULL) {
			char name_path[288];
			char buf[64];
			int fd;
			ssize_t n;
			int wrote;

			if (strncmp(ent->d_name, "dm-", 3) != 0)
				continue;
			wrote = snprintf(name_path, sizeof(name_path),
					 "/sys/block/%s/dm/name", ent->d_name);
			if (wrote < 0 || (size_t)wrote >= sizeof(name_path))
				continue;
			fd = open(name_path, O_RDONLY | O_CLOEXEC);
			if (fd < 0)
				continue;
			n = read(fd, buf, sizeof(buf) - 1);
			close(fd);
			if (n <= 0)
				continue;
			buf[n] = '\0';
			if (buf[n - 1] == '\n')
				buf[n - 1] = '\0';
			if (strcmp(buf, DM_NAME) != 0)
				continue;
			wrote = snprintf(path, pathlen, "/dev/%s", ent->d_name);
			closedir(dir);
			if (wrote < 0 || (size_t)wrote >= pathlen)
				return -1;
			if (access(path, F_OK) == 0)
				return 0;
			return -1;
		}
		closedir(dir);
		sleep_ms(100);
	}
	return -1;
}

static int setup_dm(unsigned int read_ms, const char *stage)
{
	struct dm_ioctl io;
	unsigned long long sectors;
	char table[200];
	char path[288];
	char needle[32];

	if (device_sectors(&sectors) < 0)
		return fail_probe("device size");
	if (dm_simple(DM_DEV_CREATE, 0, &io) < 0 && errno != EBUSY)
		return fail_probe("dm create");
	if (dm_load(sectors, read_ms, 0) < 0)
		return fail_probe("dm load");
	if (dm_simple(DM_DEV_SUSPEND, DM_SKIP_LOCKFS_FLAG, &io) < 0)
		return fail_probe("dm resume");
	if (wait_block(path, sizeof(path)) < 0)
		return fail_probe("dm node");
	if (dm_table_text(table, sizeof(table)) < 0)
		return fail_probe("dm table");
	snprintf(needle, sizeof(needle), "%u", read_ms);
	if (!strstr(table, needle)) {
		printf("btrfs-nowait-folio: table %s\n", table);
		return fail_probe("dm table delay");
	}
	printf("btrfs-nowait-folio: %s dev=%s table=%s\n", stage, path, table);
	fflush(stdout);
	return 0;
}

static int reload_delay(unsigned int read_ms)
{
	struct dm_ioctl io;
	unsigned long long sectors;
	char table[200];
	char needle[32];

	if (device_sectors(&sectors) < 0)
		return fail_probe("device size");
	sync();
	if (dm_simple(DM_DEV_SUSPEND, DM_SUSPEND_FLAG | DM_SKIP_LOCKFS_FLAG, &io) < 0)
		return fail_probe("dm suspend");
	if (dm_load(sectors, read_ms, 0) < 0)
		return fail_probe("dm reload");
	if (dm_simple(DM_DEV_SUSPEND, DM_SKIP_LOCKFS_FLAG, &io) < 0)
		return fail_probe("dm resume reload");
	if (dm_table_text(table, sizeof(table)) < 0)
		return fail_probe("dm table reload");
	snprintf(needle, sizeof(needle), "%u", read_ms);
	if (!strstr(table, needle)) {
		printf("btrfs-nowait-folio: table %s\n", table);
		return fail_probe("reload delay");
	}
	printf("btrfs-nowait-folio: delay table=%s\n", table);
	fflush(stdout);
	return 0;
}

static int page_resident(int fd, int *resident)
{
	void *mem;
	unsigned char vec;

	mem = mmap(NULL, PAGE_BYTES, PROT_READ, MAP_SHARED, fd, 0);
	if (mem == MAP_FAILED)
		return -1;
	vec = 0xff;
	if (mincore(mem, PAGE_BYTES, &vec) < 0) {
		munmap(mem, PAGE_BYTES);
		return -1;
	}
	munmap(mem, PAGE_BYTES);
	*resident = vec & 1;
	return 0;
}

static int set_nocow(int fd)
{
	long flags = 0;

	if (ioctl(fd, FS_IOC_GETFLAGS, &flags) < 0)
		return fail_probe("getflags");
	flags |= FS_NOCOW_FL;
	if (ioctl(fd, FS_IOC_SETFLAGS, &flags) < 0)
		return fail_probe("set nocow");
	flags = 0;
	if (ioctl(fd, FS_IOC_GETFLAGS, &flags) < 0)
		return fail_probe("getflags after nocow");
	if ((flags & FS_NOCOW_FL) == 0)
		return fail_probe("nocow not set");
	printf("btrfs-nowait-folio: flags=0x%lx\n", (unsigned long)flags);
	fflush(stdout);
	return 0;
}

static int fill_file(int fd)
{
	unsigned char buf[PAGE_BYTES];
	unsigned char got[PAGE_BYTES];
	ssize_t n;

	memset(buf, BYTE_ORIG, sizeof(buf));
	if (fallocate(fd, 0, 0, PAGE_BYTES) < 0)
		return fail_probe("fallocate");
	n = pwrite(fd, buf, sizeof(buf), 0);
	if (n != PAGE_BYTES)
		return fail_probe("pwrite");
	if (fsync(fd) < 0)
		return fail_probe("fsync");
	n = pread(fd, got, sizeof(got), 0);
	if (n != PAGE_BYTES || got[0] != BYTE_ORIG || got[PAGE_BYTES - 1] != BYTE_ORIG)
		return fail_probe("warm read");
	if (posix_fadvise(fd, 0, PAGE_BYTES, POSIX_FADV_DONTNEED) < 0)
		return fail_probe("fadvise");
	return 0;
}

static int task_state(pid_t pid, char *state, char *wchan, size_t wchan_len)
{
	char path[64];
	char buf[512];
	char *paren;
	ssize_t n;
	int fd;
	size_t i;
	size_t j = 0;

	snprintf(path, sizeof(path), "/proc/%d/stat", (int)pid);
	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return -1;
	n = read(fd, buf, sizeof(buf) - 1);
	close(fd);
	if (n <= 0)
		return -1;
	buf[n] = '\0';
	paren = strrchr(buf, ')');
	if (!paren || paren[1] != ' ' || paren[2] == '\0')
		return -1;
	*state = paren[2];

	snprintf(path, sizeof(path), "/proc/%d/wchan", (int)pid);
	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0) {
		snprintf(wchan, wchan_len, "none");
		return 0;
	}
	n = read(fd, wchan, wchan_len - 1);
	close(fd);
	if (n < 0)
		n = 0;
	wchan[n] = '\0';
	for (i = 0; wchan[i] != '\0' && j + 1 < wchan_len; i++) {
		char c = wchan[i];

		if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
		    (c >= '0' && c <= '9') || c == '_')
			buf[j++] = c;
	}
	if (j == 0) {
		snprintf(wchan, wchan_len, "none");
		return 0;
	}
	buf[j] = '\0';
	memcpy(wchan, buf, j + 1);
	return 0;
}

static void reader_main(int fd, int pipefd)
{
	unsigned char buf[PAGE_BYTES];
	struct read_report report;
	ssize_t n;
	long long start;

	memset(&report, 0, sizeof(report));
	start = nsec_now();
	do {
		n = pread(fd, buf, sizeof(buf), 0);
	} while (n < 0 && errno == EINTR);
	report.ms = (nsec_now() - start) / 1000000LL;
	report.ret = (long)n;
	report.err = (n < 0) ? errno : 0;
	report.byte = (n > 0) ? buf[0] : 0;
	if (write(pipefd, &report, sizeof(report)) != (ssize_t)sizeof(report))
		_exit(2);
	_exit(0);
}

static int nowait_write(int fd, unsigned char byte, long long *ms, long *ret, int *err)
{
	unsigned char buf[PAGE_BYTES];
	struct iovec iov;
	ssize_t n;
	long long start;

	memset(buf, byte, sizeof(buf));
	iov.iov_base = buf;
	iov.iov_len = sizeof(buf);
	errno = 0;
	start = nsec_now();
	do {
		n = pwritev2(fd, &iov, 1, 0, RWF_NOWAIT);
	} while (n < 0 && errno == EINTR);
	*ms = (nsec_now() - start) / 1000000LL;
	*ret = (long)n;
	*err = (n < 0) ? errno : 0;
	return 0;
}

static int run_race(int fd)
{
	int pipes[2];
	pid_t pid;
	int stable = 0;
	int i;
	int alive = 0;
	int status = 0;
	int resident = 1;
	char state = '?';
	char wchan[64];
	unsigned char sample = 0;
	long long write_ms = 0;
	long long follow_ms = 0;
	long write_ret = 0;
	long follow_ret = 0;
	int write_err = 0;
	int follow_err = 0;
	struct read_report report;
	ssize_t n;

	if (page_resident(fd, &resident) < 0)
		return fail_probe("mincore");
	printf("btrfs-nowait-folio: resident=%d\n", resident);
	fflush(stdout);
	if (resident)
		return fail_probe("page still cached");

	if (pipe(pipes) < 0)
		return fail_probe("pipe");
	pid = fork();
	if (pid < 0)
		return fail_probe("fork");
	if (pid == 0) {
		close(pipes[0]);
		reader_main(fd, pipes[1]);
	}
	close(pipes[1]);

	for (i = 0; i < 5000; i++) {
		pid_t got;

		got = waitpid(pid, &status, WNOHANG);
		if (got == pid)
			return fail_probe("reader exited before disk sleep");
		if (got < 0)
			return fail_probe("waitpid");
		if (task_state(pid, &state, wchan, sizeof(wchan)) < 0)
			return fail_probe("reader state");
		if (state == 'D')
			stable++;
		else
			stable = 0;
		if (stable >= 50)
			break;
		sleep_ms(1);
	}
	if (stable < 50)
		return fail_probe("reader never stayed in disk sleep");
	printf("btrfs-nowait-folio: reader state=%c wchan=%s\n", state, wchan);
	fflush(stdout);

	nowait_write(fd, BYTE_RACE, &write_ms, &write_ret, &write_err);
	if (task_state(pid, &state, wchan, sizeof(wchan)) < 0) {
		state = 'x';
		snprintf(wchan, sizeof(wchan), "gone");
		alive = 0;
	} else {
		alive = 1;
	}

	if (waitpid(pid, &status, 0) < 0)
		return fail_probe("wait reader");
	n = read(pipes[0], &report, sizeof(report));
	close(pipes[0]);
	if (n != (ssize_t)sizeof(report))
		return fail_probe("reader report");
	if (!WIFEXITED(status) || WEXITSTATUS(status) != 0)
		return fail_probe("reader exit");

	n = pread(fd, &sample, 1, 0);
	if (n != 1)
		return fail_probe("sample");
	nowait_write(fd, BYTE_FOLLOW, &follow_ms, &follow_ret, &follow_err);

	printf("btrfs-nowait-folio: result delay_ms=%d read_ms=%lld write_ms=%lld "
	       "write_ret=%ld write_errno=%d read_ret=%ld read_errno=%d "
	       "read_alive=%d read_state=%c read_wchan=%s data=%02x "
	       "read_data=%02x follow_ret=%ld follow_errno=%d follow_ms=%lld\n",
	       READ_DELAY_MS, report.ms, write_ms, write_ret, write_err,
	       report.ret, report.err, alive, state, wchan, sample, report.byte,
	       follow_ret, follow_err, follow_ms);
	fflush(stdout);
	return 0;
}

int main(void)
{
	char path[288];
	int fd;
	int resident = 1;

	_Static_assert(__alignof__(struct dm_target_spec) <= 8, "dm spec alignment");
	_Static_assert(sizeof(struct dm_ioctl) % 8 == 0, "dm ioctl size");

	if (sysconf(_SC_PAGESIZE) != PAGE_BYTES)
		return fail_probe("page size");
	if (open_control() < 0)
		return fail_probe("dm control");
	if (setup_dm(0, "setup") != 0)
		return 1;
	if (wait_block(path, sizeof(path)) < 0)
		return fail_probe("dm path");
	if (mount(path, "/mnt", "btrfs", 0, NULL) < 0)
		return fail_probe("mount");
	fd = open(FILE_PATH, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
	if (fd < 0)
		return fail_probe("create");
	if (set_nocow(fd) != 0)
		return 1;
	if (fill_file(fd) != 0)
		return 1;
	if (page_resident(fd, &resident) < 0)
		return fail_probe("mincore after drop");
	if (resident)
		return fail_probe("drop left the page cached");
	if (reload_delay(READ_DELAY_MS) != 0)
		return 1;
	if (run_race(fd) != 0)
		return 1;
	printf("btrfs-nowait-folio: probe 0 checks failed\n");
	fflush(stdout);
	return 0;
}
