// SPDX-License-Identifier: 0BSD
/*
 * What the guest of the boot test needs and busybox does not have.
 *
 *   guest-helper waitfor FILE MS
 *	Print FILE, sleep until the kernel notifies a change of it, print it
 *	again. Exit 1 when MS milliseconds pass without a change.
 *   guest-helper memhog MIB
 *	Write a number into every page of MIB MiB of memory, then read them.
 *	Exit 1 when a page holds another number.
 *   guest-helper lock MIB READY
 *	Lock MIB MiB of memory, create the file READY and wait for a signal.
 *   guest-helper fragment MIB READY
 *	The same with memory that is not locked, after every other 64 KiB of it
 *	went back to the kernel.
 *   guest-helper pipes MIB
 *	Put MIB MiB into pipes, whose pages the kernel cannot move, and free them.
 *   guest-helper listen PORT
 *	Copy one TCP connection to the standard output.
 *   guest-helper send ADDRESS PORT
 *	Copy the standard input to a TCP connection. The listener has five
 *	seconds to appear.
 *   guest-helper udp-listen PORT
 *	Copy one UDP datagram to the standard output.
 *   guest-helper udp-send ADDRESS PORT
 *	Send the standard input as one UDP datagram.
 *   guest-helper udp-gso-send ADDRESS PORT GSO LENGTH
 *	Send LENGTH bytes as one UDP datagram segmented every GSO bytes.
 *   guest-helper udp-gro-listen PORT MINLEN
 *	Read UDP until one datagram is at least MINLEN bytes and carries a
 *	UDP_GRO segment size. Print "gso=N len=N".
 *   guest-helper drop COMMAND [ARG]...
 *	Run COMMAND as a uid that cannot read a mode of 000.
 *   guest-helper timens-realtime OFFSET_SEC
 *	Verify per-time_namespace CLOCK_REALTIME offset via both direct vDSO
 *	and raw syscall, plus absolute CLOCK_REALTIME timers.
 *   guest-helper timens-shield OFFSET_SEC
 *	Verify CLOCK_TAI alignment, adjtimex/clock_adjtime NTP scrubbing,
 *	socket software timestamps (UDP/TCP/UNIX/TX errqueue/SIOCGSTAMPNS),
 *	and /dev/rtc0 + sysfs + procfs RTC isolation in a warped time_ns
 *	while init_time_ns stays unchanged.
 *   guest-helper tcp-ts-echo PORT
 *	Accept one TCP connection and echo received bytes back.
 *   guest-helper tcp-ts-pace ADDRESS PORT COUNT INTERVAL_MS FLIP_PATH
 *	Send COUNT paced TCP payloads and verify echoed bytes. When FLIP_PATH
 *	is not "-", update that sysctl mid-connection to check monotonicity.
 *   guest-helper tcp-ts-sniff IFACE PORT MIN_PACKETS TIMEOUT_MS READY_PATH
 *	Capture live TCP packets destined to PORT on IFACE via AF_PACKET,
 *	verify non-decreasing TSval, and report measured TSval rate in ppm.
 *   guest-helper churn SECONDS GROUP...
 *	Sixteen processes compute, sleep, yield and fork while they change
 *	their CPU, scheduling policy, nice level and cgroup at random. Exit 1
 *	when a process fails.
 *   guest-helper starve MS
 *	Compute for MS milliseconds with the policy SCHED_IDLE and go on, while a
 *	child with the policy SCHED_OTHER computes as well. Print the pid of the
 *	child. Neither ends by itself.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <linux/errqueue.h>
#include <linux/futex.h>
#include <linux/if_ether.h>
#include <linux/if_packet.h>
#include <linux/net_tstamp.h>
#include <linux/rtc.h>
#include <linux/sched/types.h>
#include <linux/sockios.h>
#include <linux/stat.h>
#include <net/if.h>
#include <netinet/in.h>
#include <netinet/ip.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/timerfd.h>
#include <sys/timex.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifndef CLONE_NEWTIME
#define CLONE_NEWTIME 0x00000080
#endif
#ifndef CLOCK_TAI
#define CLOCK_TAI 11
#endif
#ifndef ADJ_SETOFFSET
#define ADJ_SETOFFSET 0x0100
#endif
#ifndef ADJ_TAI
#define ADJ_TAI 0x0080
#endif
#ifndef ADJ_OFFSET_SS_READ
#define ADJ_OFFSET_SS_READ 0xa001
#endif

static int waitfor(const char *path, int ms)
{
	struct pollfd p = { .events = POLLPRI };
	char buf[4096];
	ssize_t n;
	int i;

	p.fd = open(path, O_RDONLY);
	if (p.fd < 0)
		return 1;
	for (i = 0; i < 2; i++) {
		if (i && poll(&p, 1, ms) != 1)
			return 1;
		n = pread(p.fd, buf, sizeof(buf), 0);
		if (n <= 0 || write(STDOUT_FILENO, buf, n) != n)
			return 1;
	}
	return 0;
}

static int memhog(size_t mib)
{
	size_t i, step = 4096 / sizeof(i), count = (mib << 20) / sizeof(i);
	volatile size_t *p;

	p = mmap(NULL, mib << 20, PROT_READ | PROT_WRITE,
		 MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
	if (p == MAP_FAILED)
		return 1;
	for (i = 0; i < count; i += step)
		p[i] = i;
	for (i = 0; i < count; i += step)
		if (p[i] != i)
			return 1;
	return 0;
}

static int hold(size_t mib, const char *ready, int locked)
{
	size_t i, size = mib << 20, piece = 65536;
	char *p;
	int fd;

	p = mmap(NULL, size, PROT_READ | PROT_WRITE,
		 MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
	if (p == MAP_FAILED)
		return 1;
	/* A kernel without huge pages refuses this, and does not need it. */
	madvise(p, size, MADV_NOHUGEPAGE);
	if (locked && mlock(p, size))
		return 1;
	if (!locked) {
		memset(p, 1, size);
		for (i = 0; i < size; i += 2 * piece)
			if (madvise(p + i, piece, MADV_DONTNEED))
				return 1;
	}
	fd = open(ready, O_CREAT | O_WRONLY, 0600);
	if (fd < 0)
		return 1;
	close(fd);
	pause();
	return 1;
}

static int pipes(size_t mib)
{
	/* Two descriptors for each pipe, which the usual limit of 1024 just holds. */
	struct rlimit files = { 2 * mib + 64, 2 * mib + 64 };
	static char buf[1 << 20];
	int fd[2];

	if (setrlimit(RLIMIT_NOFILE, &files))
		return 1;
	while (mib--)
		if (pipe(fd) || fcntl(fd[1], F_SETPIPE_SZ, sizeof(buf)) < 0 ||
		    write(fd[1], buf, sizeof(buf)) != sizeof(buf))
			return 1;
	return 0;
}

static int copy(int in, int out)
{
	static char buf[65536];
	ssize_t n, done, put;

	while ((n = read(in, buf, sizeof(buf))) > 0) {
		for (done = 0; done < n; done += put) {
			put = write(out, buf + done, n - done);
			if (put <= 0)
				return 1;
		}
	}
	return n < 0;
}

static int receive(int port)
{
	struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(port) };
	int one = 1, s = socket(AF_INET, SOCK_STREAM, 0);

	setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	if (bind(s, (struct sockaddr *)&a, sizeof(a)) || listen(s, 1))
		return 1;
	return copy(accept(s, NULL, NULL), STDOUT_FILENO);
}

static int transmit(const char *address, int port)
{
	struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(port) };
	int s, tries;

	if (inet_pton(AF_INET, address, &a.sin_addr) != 1)
		return 1;
	for (tries = 0; tries < 50; tries++) {
		s = socket(AF_INET, SOCK_STREAM, 0);
		if (!connect(s, (struct sockaddr *)&a, sizeof(a)))
			return copy(STDIN_FILENO, s);
		close(s);
		usleep(100000);
	}
	return 1;
}

static int udp_receive(int port)
{
	struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(port) };
	char buf[2048];
	ssize_t n;
	int s = socket(AF_INET, SOCK_DGRAM, 0);

	if (s < 0 || bind(s, (struct sockaddr *)&a, sizeof(a)))
		return 1;
	n = recv(s, buf, sizeof(buf), 0);
	if (n < 0 || write(STDOUT_FILENO, buf, n) != n)
		return 1;
	return 0;
}

static int udp_transmit(const char *address, int port)
{
	struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(port) };
	char buf[2048];
	ssize_t n;
	int s;

	if (inet_pton(AF_INET, address, &a.sin_addr) != 1)
		return 1;
	n = read(STDIN_FILENO, buf, sizeof(buf));
	if (n <= 0)
		return 1;
	s = socket(AF_INET, SOCK_DGRAM, 0);
	if (s < 0 || sendto(s, buf, n, 0, (struct sockaddr *)&a, sizeof(a)) != n)
		return 1;
	return 0;
}

/* Linux SOL_UDP / UDP_SEGMENT / UDP_GRO. The names are not in every libc. */
#ifndef SOL_UDP
#define SOL_UDP 17
#endif
#ifndef UDP_SEGMENT
#define UDP_SEGMENT 103
#endif
#ifndef UDP_GRO
#define UDP_GRO 104
#endif

static int udp_gso_send(const char *address, int port, int gso, int length)
{
	struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(port) };
	char buf[4096];
	int s, i;

	if (gso < 1 || length <= gso || length > (int)sizeof(buf))
		return 1;
	if (inet_pton(AF_INET, address, &a.sin_addr) != 1)
		return 1;
	for (i = 0; i < length; i++)
		buf[i] = (char)('A' + (i % 26));
	s = socket(AF_INET, SOCK_DGRAM, 0);
	if (s < 0)
		return 1;
	if (setsockopt(s, SOL_UDP, UDP_SEGMENT, &gso, sizeof(gso)) != 0)
		return 1;
	if (sendto(s, buf, (size_t)length, 0, (struct sockaddr *)&a, sizeof(a)) != length)
		return 1;
	return 0;
}

static int udp_gro_listen(int port, int minlen)
{
	struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(port) };
	struct timeval tv = { .tv_sec = 15 };
	char buf[4096];
	char ctrl[CMSG_SPACE(sizeof(int))];
	char line[64];
	struct iovec iov;
	struct msghdr msg;
	struct cmsghdr *cmsg;
	int s, gso, wrote;
	ssize_t n;

	s = socket(AF_INET, SOCK_DGRAM, 0);
	if (s < 0 || bind(s, (struct sockaddr *)&a, sizeof(a)))
		return 1;
	gso = 1;
	if (setsockopt(s, SOL_UDP, UDP_GRO, &gso, sizeof(gso)) != 0)
		return 1;
	if (setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) != 0)
		return 1;
	for (;;) {
		memset(&msg, 0, sizeof(msg));
		iov.iov_base = buf;
		iov.iov_len = sizeof(buf);
		msg.msg_iov = &iov;
		msg.msg_iovlen = 1;
		msg.msg_control = ctrl;
		msg.msg_controllen = sizeof(ctrl);
		n = recvmsg(s, &msg, 0);
		if (n < 0)
			return 1;
		gso = 0;
		for (cmsg = CMSG_FIRSTHDR(&msg); cmsg != NULL; cmsg = CMSG_NXTHDR(&msg, cmsg)) {
			if (cmsg->cmsg_level == SOL_UDP && cmsg->cmsg_type == UDP_GRO &&
			    cmsg->cmsg_len >= CMSG_LEN(sizeof(int)))
				memcpy(&gso, CMSG_DATA(cmsg), sizeof(gso));
		}
		if (n >= (ssize_t)minlen && gso > 0)
			break;
	}
	wrote = snprintf(line, sizeof(line), "gso=%d len=%d\n", gso, (int)n);
	if (wrote < 0 || write(STDOUT_FILENO, line, (size_t)wrote) != wrote)
		return 1;
	return 0;
}

static int drop(char **argv)
{
	gid_t unused = 0;

	if (setgroups(0, &unused) != 0)
		return 1;
	if (setregid(65534, 65534) != 0)
		return 1;
	if (setreuid(65534, 65534) != 0)
		return 1;
	execvp(argv[0], argv);
	return 1;
}

static void *vdso_lookup(const char *name)
{
	unsigned long base = getauxval(AT_SYSINFO_EHDR);
	const Elf64_Ehdr *ehdr;
	const Elf64_Phdr *phdr;
	const Elf64_Dyn *dyn = NULL;
	const Elf64_Sym *symtab = NULL;
	const char *strtab = NULL;
	const uint32_t *hash = NULL;
	unsigned long bias = 0;
	int have_load = 0;
	uint32_t i, nsyms = 0;

	if (!base)
		return NULL;
	ehdr = (const Elf64_Ehdr *)base;
	phdr = (const Elf64_Phdr *)(base + ehdr->e_phoff);
	for (i = 0; i < ehdr->e_phnum; i++) {
		if (phdr[i].p_type == PT_LOAD && !have_load) {
			bias = base - phdr[i].p_vaddr;
			have_load = 1;
		} else if (phdr[i].p_type == PT_DYNAMIC) {
			dyn = (const Elf64_Dyn *)(base + phdr[i].p_offset);
		}
	}
	if (!have_load || !dyn)
		return NULL;
	for (; dyn->d_tag != DT_NULL; dyn++) {
		switch (dyn->d_tag) {
		case DT_SYMTAB:
			symtab = (const Elf64_Sym *)(bias + dyn->d_un.d_ptr);
			break;
		case DT_STRTAB:
			strtab = (const char *)(bias + dyn->d_un.d_ptr);
			break;
		case DT_HASH:
			hash = (const uint32_t *)(bias + dyn->d_un.d_ptr);
			break;
		}
	}
	if (!symtab || !strtab || !hash)
		return NULL;
	nsyms = hash[1];
	for (i = 0; i < nsyms; i++) {
		if (!strcmp(strtab + symtab[i].st_name, name))
			return (void *)(bias + symtab[i].st_value);
	}
	return NULL;
}

typedef int (*vdso_clock_gettime_fn)(clockid_t, struct timespec *);
typedef int (*vdso_gettimeofday_fn)(struct timeval *, struct timezone *);
typedef time_t (*vdso_time_fn)(time_t *);

struct timens_sample {
	long long vdso_sec;
	long long vdso_nsec;
	long long sys_sec;
	long long sys_nsec;
	long long coarse_vdso_sec;
	long long coarse_sys_sec;
	long long tai_vdso_sec;
	long long tai_sys_sec;
	long long mono_vdso_sec;
	long long mono_sys_sec;
	long long gtod_vdso_sec;
	long long gtod_sys_sec;
	long long time_vdso_sec;
	long long time_sys_sec;
	long long adj_ro_sec;
	long long stat_mtime;
	long long statx_mtime;
	long long utimes_mtime;
	long long nsleep_ms;
	long long timerfd_ms;
	long long futex_ms;
	int settime_eperm;
	int settod_eperm;
	int adj_eperm;
	int err;
};

static long long mono_ms_now(void)
{
	struct timespec ts;

	if (syscall(SYS_clock_gettime, CLOCK_MONOTONIC, &ts) != 0)
		return -1;
	return (long long)ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;
}

static int timens_realtime_test(long long offset_sec)
{
	vdso_clock_gettime_fn v_cgt = vdso_lookup("__vdso_clock_gettime");
	vdso_gettimeofday_fn v_gtod = vdso_lookup("__vdso_gettimeofday");
	vdso_time_fn v_time = vdso_lookup("__vdso_time");
	struct timespec p_before_vdso, p_before_sys, p_after_vdso, p_after_sys;
	struct timespec p_tai_vdso, p_tai_sys, p_mono_vdso;
	struct stat host_st;
	struct timens_sample sample;
	const char *probe_path = "/tmp/timens-stat-probe";
	char buf[256];
	int pipefd[2], fd, status;
	pid_t pid;
	ssize_t n;

	if (!v_cgt || !v_gtod || !v_time) {
		fprintf(stderr, "reason: vDSO symbols missing\n");
		return 1;
	}
	if (v_cgt(CLOCK_REALTIME, &p_before_vdso) != 0 ||
	    syscall(SYS_clock_gettime, CLOCK_REALTIME, &p_before_sys) != 0 ||
	    v_cgt(CLOCK_TAI, &p_tai_vdso) != 0 ||
	    syscall(SYS_clock_gettime, CLOCK_TAI, &p_tai_sys) != 0 ||
	    v_cgt(CLOCK_MONOTONIC, &p_mono_vdso) != 0) {
		fprintf(stderr, "reason: parent clock_gettime failed\n");
		return 1;
	}
	if (llabs((long long)p_before_vdso.tv_sec - (long long)p_before_sys.tv_sec) > 1 ||
	    llabs((long long)p_tai_vdso.tv_sec - (long long)p_tai_sys.tv_sec) > 1) {
		fprintf(stderr, "reason: parent vDSO/syscall mismatch\n");
		return 1;
	}

	if (unshare(CLONE_NEWTIME) != 0) {
		fprintf(stderr, "reason: unshare(CLONE_NEWTIME) failed: %s\n", strerror(errno));
		return 1;
	}
	fd = open("/proc/self/timens_offsets", O_WRONLY);
	if (fd < 0) {
		fprintf(stderr, "reason: open /proc/self/timens_offsets failed: %s\n", strerror(errno));
		return 1;
	}
	n = snprintf(buf, sizeof(buf), "realtime %lld 0\n", offset_sec);
	if (write(fd, buf, (size_t)n) != n) {
		fprintf(stderr, "reason: write realtime offset failed: %s\n", strerror(errno));
		close(fd);
		return 1;
	}
	close(fd);

	fd = open("/proc/self/timens_offsets", O_RDONLY);
	if (fd < 0) {
		fprintf(stderr, "reason: reopen timens_offsets failed\n");
		return 1;
	}
	n = read(fd, buf, sizeof(buf) - 1);
	close(fd);
	if (n <= 0) {
		fprintf(stderr, "reason: read timens_offsets failed\n");
		return 1;
	}
	buf[n] = '\0';
	if (!strstr(buf, "realtime")) {
		fprintf(stderr, "reason: realtime missing from timens_offsets: %s\n", buf);
		return 1;
	}

	unlink(probe_path);
	if (pipe(pipefd) != 0)
		return 1;
	pid = fork();
	if (pid < 0)
		return 1;
	if (pid == 0) {
		struct timespec c_vdso, c_sys, cc_vdso, cc_sys, target;
		struct timespec tai_vdso, tai_sys, mono_vdso, mono_sys;
		struct timespec ut[2];
		struct timeval tv_vdso, tv_sys;
		struct timex tx_wr, tx_ro;
		struct itimerspec its;
		struct stat st;
		struct statx stx;
		uint32_t futex_word = 0;
		long long t0, t1;
		uint64_t exp = 0;
		int tfd, pfd;

		close(pipefd[0]);
		memset(&sample, 0, sizeof(sample));
		sample.err = 1;

		if (v_cgt(CLOCK_REALTIME, &c_vdso) == 0 &&
		    syscall(SYS_clock_gettime, CLOCK_REALTIME, &c_sys) == 0 &&
		    v_cgt(CLOCK_REALTIME_COARSE, &cc_vdso) == 0 &&
		    syscall(SYS_clock_gettime, CLOCK_REALTIME_COARSE, &cc_sys) == 0 &&
		    v_cgt(CLOCK_TAI, &tai_vdso) == 0 &&
		    syscall(SYS_clock_gettime, CLOCK_TAI, &tai_sys) == 0 &&
		    v_cgt(CLOCK_MONOTONIC, &mono_vdso) == 0 &&
		    syscall(SYS_clock_gettime, CLOCK_MONOTONIC, &mono_sys) == 0 &&
		    v_gtod(&tv_vdso, NULL) == 0 &&
		    syscall(SYS_gettimeofday, &tv_sys, NULL) == 0) {
			sample.vdso_sec = c_vdso.tv_sec;
			sample.vdso_nsec = c_vdso.tv_nsec;
			sample.sys_sec = c_sys.tv_sec;
			sample.sys_nsec = c_sys.tv_nsec;
			sample.coarse_vdso_sec = cc_vdso.tv_sec;
			sample.coarse_sys_sec = cc_sys.tv_sec;
			sample.tai_vdso_sec = tai_vdso.tv_sec;
			sample.tai_sys_sec = tai_sys.tv_sec;
			sample.mono_vdso_sec = mono_vdso.tv_sec;
			sample.mono_sys_sec = mono_sys.tv_sec;
			sample.gtod_vdso_sec = tv_vdso.tv_sec;
			sample.gtod_sys_sec = tv_sys.tv_sec;
			sample.time_vdso_sec = (long long)v_time(NULL);
			sample.time_sys_sec = (long long)syscall(SYS_time, NULL);

			/* Mutating host wall clock from a non-init timens must return EPERM. */
			if (syscall(SYS_clock_settime, CLOCK_REALTIME, &c_vdso) == -1 &&
			    errno == EPERM)
				sample.settime_eperm = 1;
			if (syscall(SYS_settimeofday, &tv_vdso, NULL) == -1 &&
			    errno == EPERM)
				sample.settod_eperm = 1;
			memset(&tx_wr, 0, sizeof(tx_wr));
			tx_wr.modes = ADJ_SETOFFSET;
			tx_wr.time.tv_sec = 10;
			if (adjtimex(&tx_wr) == -1 && errno == EPERM)
				sample.adj_eperm = 1;

			/* Read-only adjtimex must succeed and report shifted time. */
			memset(&tx_ro, 0, sizeof(tx_ro));
			if (adjtimex(&tx_ro) >= 0)
				sample.adj_ro_sec = tx_ro.time.tv_sec;

			/* Inode stat/statx and utimensat coherence without double-offset. */
			pfd = open(probe_path, O_CREAT | O_TRUNC | O_WRONLY, 0644);
			if (pfd >= 0) {
				if (write(pfd, "x", 1) == 1 && close(pfd) == 0 &&
				    stat(probe_path, &st) == 0 &&
				    syscall(SYS_statx, AT_FDCWD, probe_path, 0,
					    STATX_MTIME, &stx) == 0) {
					sample.stat_mtime = st.st_mtime;
					sample.statx_mtime = stx.stx_mtime.tv_sec;
					ut[0].tv_sec = c_vdso.tv_sec - 120;
					ut[0].tv_nsec = 0;
					ut[1].tv_sec = c_vdso.tv_sec - 120;
					ut[1].tv_nsec = 0;
					if (utimensat(AT_FDCWD, probe_path, ut, 0) == 0 &&
					    stat(probe_path, &st) == 0)
						sample.utimes_mtime = st.st_mtime;
				}
			}

			/* Absolute CLOCK_REALTIME nanosleep (+50 ms) */
			target = c_vdso;
			target.tv_nsec += 50000000L;
			if (target.tv_nsec >= 1000000000L) {
				target.tv_sec += 1;
				target.tv_nsec -= 1000000000L;
			}
			t0 = mono_ms_now();
			if (syscall(SYS_clock_nanosleep, CLOCK_REALTIME,
				    TIMER_ABSTIME, &target, NULL) == 0) {
				t1 = mono_ms_now();
				sample.nsleep_ms = t1 - t0;

				/* Absolute CLOCK_REALTIME timerfd (+50 ms) */
				tfd = timerfd_create(CLOCK_REALTIME, 0);
				if (tfd >= 0 && v_cgt(CLOCK_REALTIME, &target) == 0) {
					target.tv_nsec += 50000000L;
					if (target.tv_nsec >= 1000000000L) {
						target.tv_sec += 1;
						target.tv_nsec -= 1000000000L;
					}
					memset(&its, 0, sizeof(its));
					its.it_value = target;
					t0 = mono_ms_now();
					if (timerfd_settime(tfd, TFD_TIMER_ABSTIME, &its, NULL) == 0 &&
					    read(tfd, &exp, sizeof(exp)) == sizeof(exp) &&
					    exp >= 1) {
						t1 = mono_ms_now();
						sample.timerfd_ms = t1 - t0;

						/* Absolute CLOCK_REALTIME futex (+50 ms) */
						if (v_cgt(CLOCK_REALTIME, &target) == 0) {
							target.tv_nsec += 50000000L;
							if (target.tv_nsec >= 1000000000L) {
								target.tv_sec += 1;
								target.tv_nsec -= 1000000000L;
							}
							t0 = mono_ms_now();
							if (syscall(SYS_futex, &futex_word,
								    FUTEX_WAIT_BITSET |
								    FUTEX_CLOCK_REALTIME,
								    0, &target, NULL,
								    FUTEX_BITSET_MATCH_ANY) == -1 &&
							    errno == ETIMEDOUT) {
								t1 = mono_ms_now();
								sample.futex_ms = t1 - t0;
								sample.err = 0;
							}
						}
					}
					close(tfd);
				}
			}
		}
		if (write(pipefd[1], &sample, sizeof(sample)) != sizeof(sample))
			_exit(1);
		close(pipefd[1]);
		_exit(sample.err);
	}

	close(pipefd[1]);
	n = read(pipefd[0], &sample, sizeof(sample));
	close(pipefd[0]);
	if (waitpid(pid, &status, 0) != pid || !WIFEXITED(status) ||
	    WEXITSTATUS(status) != 0 || n != sizeof(sample) || sample.err != 0) {
		unlink(probe_path);
		fprintf(stderr, "reason: child timens probe failed\n");
		return 1;
	}

	if (v_cgt(CLOCK_REALTIME, &p_after_vdso) != 0 ||
	    syscall(SYS_clock_gettime, CLOCK_REALTIME, &p_after_sys) != 0) {
		unlink(probe_path);
		return 1;
	}
	if (stat(probe_path, &host_st) != 0) {
		unlink(probe_path);
		fprintf(stderr, "reason: host stat on probe file failed\n");
		return 1;
	}
	unlink(probe_path);

	/* Host clock must stay unchanged across child time_ns warp and denied settime. */
	if (llabs((long long)p_after_vdso.tv_sec - (long long)p_before_vdso.tv_sec) > 5 ||
	    llabs((long long)p_after_vdso.tv_sec - (long long)p_after_sys.tv_sec) > 1) {
		fprintf(stderr, "reason: host CLOCK_REALTIME changed (%lld -> %lld)\n",
			(long long)p_before_vdso.tv_sec, (long long)p_after_vdso.tv_sec);
		return 1;
	}
	if (!sample.settime_eperm || !sample.settod_eperm || !sample.adj_eperm) {
		fprintf(stderr, "reason: host clock mutation not denied (settime=%d settod=%d adj=%d)\n",
			sample.settime_eperm, sample.settod_eperm, sample.adj_eperm);
		return 1;
	}

	/* Child vDSO and syscall clocks must agree and reflect exact offset. */
	if (llabs(sample.vdso_sec - sample.sys_sec) > 1 ||
	    llabs(sample.coarse_vdso_sec - sample.coarse_sys_sec) > 1 ||
	    llabs(sample.tai_vdso_sec - sample.tai_sys_sec) > 1 ||
	    llabs(sample.mono_vdso_sec - sample.mono_sys_sec) > 1 ||
	    llabs(sample.gtod_vdso_sec - sample.gtod_sys_sec) > 1 ||
	    llabs(sample.time_vdso_sec - sample.time_sys_sec) > 1) {
		fprintf(stderr, "reason: child vDSO/syscall mismatch\n");
		return 1;
	}
	if (llabs(sample.mono_vdso_sec - (long long)p_mono_vdso.tv_sec) > 5) {
		fprintf(stderr, "reason: CLOCK_MONOTONIC shifted in realtime-only timens\n");
		return 1;
	}
	long long host_tai_delta = (long long)p_tai_vdso.tv_sec - (long long)p_before_vdso.tv_sec;
	long long child_tai_delta = sample.tai_vdso_sec - sample.vdso_sec;

	if (llabs(child_tai_delta - host_tai_delta) > 1 ||
	    llabs((sample.tai_vdso_sec - (long long)p_tai_vdso.tv_sec) - offset_sec) > 2) {
		fprintf(stderr, "reason: CLOCK_TAI incoherent (host_d=%lld child_d=%lld)\n",
			host_tai_delta, child_tai_delta);
		return 1;
	}
	if (llabs((sample.vdso_sec - (long long)p_after_vdso.tv_sec) - offset_sec) > 2 ||
	    llabs((sample.sys_sec - (long long)p_after_sys.tv_sec) - offset_sec) > 2 ||
	    llabs((sample.coarse_vdso_sec - (long long)p_after_vdso.tv_sec) - offset_sec) > 2 ||
	    llabs((sample.gtod_vdso_sec - (long long)p_after_vdso.tv_sec) - offset_sec) > 2 ||
	    llabs((sample.time_vdso_sec - (long long)p_after_vdso.tv_sec) - offset_sec) > 2 ||
	    llabs((sample.adj_ro_sec - (long long)p_after_vdso.tv_sec) - offset_sec) > 2) {
		fprintf(stderr, "reason: child offset mismatch (host=%lld child_vdso=%lld child_sys=%lld adj=%lld want_off=%lld)\n",
			(long long)p_after_vdso.tv_sec, sample.vdso_sec, sample.sys_sec,
			sample.adj_ro_sec, offset_sec);
		return 1;
	}
	if (llabs(sample.stat_mtime - sample.vdso_sec) > 2 ||
	    llabs(sample.statx_mtime - sample.vdso_sec) > 2 ||
	    llabs(sample.utimes_mtime - (sample.vdso_sec - 120)) > 2 ||
	    llabs((long long)host_st.st_mtime - ((long long)p_after_vdso.tv_sec - 120)) > 2) {
		fprintf(stderr, "reason: inode stat/utimensat mismatch (stat=%lld statx=%lld ut=%lld host_st=%lld)\n",
			sample.stat_mtime, sample.statx_mtime, sample.utimes_mtime,
			(long long)host_st.st_mtime);
		return 1;
	}
	if (sample.nsleep_ms < 20 || sample.nsleep_ms > 1000 ||
	    sample.timerfd_ms < 20 || sample.timerfd_ms > 1000 ||
	    sample.futex_ms < 20 || sample.futex_ms > 1000) {
		fprintf(stderr, "reason: absolute CLOCK_REALTIME wait out of range (nsleep=%lldms timerfd=%lldms futex=%lldms)\n",
			sample.nsleep_ms, sample.timerfd_ms, sample.futex_ms);
		return 1;
	}

	printf("ok timens offset=%lld host_vdso=%lld host_sys=%lld child_vdso=%lld.%09lld child_sys=%lld.%09lld tai_vdso=%lld tai_sys=%lld coarse_vdso=%lld gtod_vdso=%lld time_vdso=%lld adj_ro=%lld stat_mtime=%lld host_mtime=%lld eperm=1 nsleep_ms=%lld timerfd_ms=%lld futex_ms=%lld\n",
	       offset_sec,
	       (long long)p_after_vdso.tv_sec,
	       (long long)p_after_sys.tv_sec,
	       sample.vdso_sec, sample.vdso_nsec,
	       sample.sys_sec, sample.sys_nsec,
	       sample.tai_vdso_sec, sample.tai_sys_sec,
	       sample.coarse_vdso_sec,
	       sample.gtod_vdso_sec,
	       sample.time_vdso_sec,
	       sample.adj_ro_sec,
	       sample.stat_mtime,
	       (long long)host_st.st_mtime,
	       sample.nsleep_ms,
	       sample.timerfd_ms,
	       sample.futex_ms);
	fflush(stdout);
	return 0;
}

struct sock_ts_sample {
	long long udp_ts_sec;
	long long udp_tsns_sec;
	long long udp_peek_sec;
	long long udp_peek_nsec;
	long long udp_real_sec;
	long long udp_real_nsec;
	long long udp_rx_tsing_sec;
	long long udp_tx_tsing_sec;
	long long udp_ioctl1_sec;
	long long udp_ioctl1_nsec;
	long long udp_ioctl2_sec;
	long long udp_ioctl2_nsec;
	long long tcp_tsns_sec;
	long long tcp_tsing_sec;
	long long unix_tsns_sec;
};

static int extract_cmsg_ts(struct msghdr *msg, struct timeval *tv_out,
			   struct timespec *ts_out, struct timespec *tsing_out)
{
	struct cmsghdr *cm;
	int got = 0;

	for (cm = CMSG_FIRSTHDR(msg); cm; cm = CMSG_NXTHDR(msg, cm)) {
		if (cm->cmsg_level != SOL_SOCKET)
			continue;
		if (tv_out && cm->cmsg_type == SCM_TIMESTAMP &&
		    cm->cmsg_len >= CMSG_LEN(sizeof(*tv_out))) {
			memcpy(tv_out, CMSG_DATA(cm), sizeof(*tv_out));
			got |= 1;
		} else if (ts_out && cm->cmsg_type == SCM_TIMESTAMPNS &&
			   cm->cmsg_len >= CMSG_LEN(sizeof(*ts_out))) {
			memcpy(ts_out, CMSG_DATA(cm), sizeof(*ts_out));
			got |= 2;
		} else if (tsing_out && cm->cmsg_type == SCM_TIMESTAMPING &&
			   cm->cmsg_len >= CMSG_LEN(3 * sizeof(*tsing_out))) {
			struct timespec arr[3];

			memcpy(arr, CMSG_DATA(cm), sizeof(arr));
			*tsing_out = arr[0];
			got |= 4;
		}
	}
	return got;
}

/*
 * The kernel turns time stamps of received packets on in a work item, some time
 * after the first socket asks for them, and off again after the last one. TCP
 * reports nothing for a packet that came before. Returns a socket that asks,
 * once a packet has a stamp. While it is open, they stay on for every socket.
 */
static int keep_rx_timestamps(void)
{
	int flags = SOF_TIMESTAMPING_SOFTWARE | SOF_TIMESTAMPING_RX_SOFTWARE;
	struct sockaddr_in a = { .sin_family = AF_INET };
	socklen_t alen = sizeof(a);
	char data, cbuf[256];
	struct iovec iov = { .iov_base = &data, .iov_len = 1 };
	struct timespec stamp;
	int tries, fd = socket(AF_INET, SOCK_DGRAM, 0);

	a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	if (fd < 0 || bind(fd, (struct sockaddr *)&a, sizeof(a)) < 0 ||
	    getsockname(fd, (struct sockaddr *)&a, &alen) < 0 ||
	    setsockopt(fd, SOL_SOCKET, SO_TIMESTAMPING, &flags, sizeof(flags)) < 0)
		goto fail;
	for (tries = 0; tries < 1000; tries++) {
		struct msghdr msg = {
			.msg_iov = &iov, .msg_iovlen = 1,
			.msg_control = cbuf, .msg_controllen = sizeof(cbuf),
		};

		if (sendto(fd, "k", 1, 0, (struct sockaddr *)&a, sizeof(a)) != 1 ||
		    recvmsg(fd, &msg, 0) != 1)
			goto fail;
		if (extract_cmsg_ts(&msg, NULL, NULL, &stamp) & 4)
			return fd;
		usleep(10000);
	}
fail:
	if (fd >= 0)
		close(fd);
	return -1;
}

static int probe_sock_timestamps(struct sock_ts_sample *out)
{
	struct sockaddr_in a = { 0 }, dst = { 0 };
	socklen_t alen = sizeof(a);
	int one = 1, rx = -1, tx = -1, ls = -1, cs = -1, as = -1;
	int sv[2] = { -1, -1 };
	char data[16], cbuf[256];
	struct iovec iov = { .iov_base = data, .iov_len = sizeof(data) };
	struct msghdr msg;
	struct timeval tv = { 0 };
	struct timespec ts = { 0 }, ts2 = { 0 }, tsing = { 0 };
	int tsflags, got;

	memset(out, 0, sizeof(*out));

	/* 1. UDP loopback: SO_TIMESTAMP */
	rx = socket(AF_INET, SOCK_DGRAM, 0);
	tx = socket(AF_INET, SOCK_DGRAM, 0);
	if (rx < 0 || tx < 0)
		goto fail;
	a.sin_family = AF_INET;
	a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	if (bind(rx, (struct sockaddr *)&a, sizeof(a)) < 0 ||
	    getsockname(rx, (struct sockaddr *)&dst, &alen) < 0)
		goto fail;
	if (setsockopt(rx, SOL_SOCKET, SO_TIMESTAMP, &one, sizeof(one)) < 0)
		goto fail;
	if (sendto(tx, "a", 1, 0, (struct sockaddr *)&dst, sizeof(dst)) != 1)
		goto fail;
	memset(&msg, 0, sizeof(msg));
	msg.msg_iov = &iov;
	msg.msg_iovlen = 1;
	msg.msg_control = cbuf;
	msg.msg_controllen = sizeof(cbuf);
	if (recvmsg(rx, &msg, 0) != 1 ||
	    !(extract_cmsg_ts(&msg, &tv, NULL, NULL) & 1))
		goto fail;
	out->udp_ts_sec = tv.tv_sec;
	close(rx);
	rx = -1;

	/* 2. UDP loopback: SO_TIMESTAMPNS + MSG_PEEK no-double-offset + SO_TIMESTAMPING RX/TX */
	rx = socket(AF_INET, SOCK_DGRAM, 0);
	if (rx < 0)
		goto fail;
	alen = sizeof(dst);
	if (bind(rx, (struct sockaddr *)&a, sizeof(a)) < 0 ||
	    getsockname(rx, (struct sockaddr *)&dst, &alen) < 0)
		goto fail;
	if (setsockopt(rx, SOL_SOCKET, SO_TIMESTAMPNS, &one, sizeof(one)) < 0)
		goto fail;
	tsflags = SOF_TIMESTAMPING_SOFTWARE | SOF_TIMESTAMPING_RX_SOFTWARE;
	if (setsockopt(rx, SOL_SOCKET, SO_TIMESTAMPING, &tsflags, sizeof(tsflags)) < 0)
		goto fail;
	tsflags = SOF_TIMESTAMPING_SOFTWARE | SOF_TIMESTAMPING_TX_SOFTWARE;
	if (setsockopt(tx, SOL_SOCKET, SO_TIMESTAMPING, &tsflags, sizeof(tsflags)) < 0)
		goto fail;
	if (sendto(tx, "b", 1, 0, (struct sockaddr *)&dst, sizeof(dst)) != 1)
		goto fail;

	/* MSG_PEEK first */
	memset(&msg, 0, sizeof(msg));
	msg.msg_iov = &iov;
	msg.msg_iovlen = 1;
	msg.msg_control = cbuf;
	msg.msg_controllen = sizeof(cbuf);
	if (recvmsg(rx, &msg, MSG_PEEK) != 1)
		goto fail;
	got = extract_cmsg_ts(&msg, NULL, &ts, &tsing);
	if ((got & 6) != 6)
		goto fail;
	out->udp_peek_sec = ts.tv_sec;
	out->udp_peek_nsec = ts.tv_nsec;

	/* Real recvmsg must return identical timestamp (no double-shift) */
	memset(&msg, 0, sizeof(msg));
	msg.msg_iov = &iov;
	msg.msg_iovlen = 1;
	msg.msg_control = cbuf;
	msg.msg_controllen = sizeof(cbuf);
	if (recvmsg(rx, &msg, 0) != 1)
		goto fail;
	got = extract_cmsg_ts(&msg, NULL, &ts, &tsing);
	if ((got & 6) != 6)
		goto fail;
	out->udp_tsns_sec = ts.tv_sec;
	out->udp_real_sec = ts.tv_sec;
	out->udp_real_nsec = ts.tv_nsec;
	out->udp_rx_tsing_sec = tsing.tv_sec;

	/* TX software timestamp via MSG_ERRQUEUE */
	{
		struct pollfd pfd = { .fd = tx, .events = POLLERR };

		if (poll(&pfd, 1, 1000) != 1)
			goto fail;
		memset(&msg, 0, sizeof(msg));
		msg.msg_iov = &iov;
		msg.msg_iovlen = 1;
		msg.msg_control = cbuf;
		msg.msg_controllen = sizeof(cbuf);
		if (recvmsg(tx, &msg, MSG_ERRQUEUE) < 0 ||
		    !(extract_cmsg_ts(&msg, NULL, NULL, &tsing) & 4))
			goto fail;
		out->udp_tx_tsing_sec = tsing.tv_sec;
	}
	close(rx);
	close(tx);
	rx = tx = -1;

	/* 3. UDP SIOCGSTAMPNS called twice (no double-shift) */
	rx = socket(AF_INET, SOCK_DGRAM, 0);
	tx = socket(AF_INET, SOCK_DGRAM, 0);
	if (rx < 0 || tx < 0)
		goto fail;
	alen = sizeof(dst);
	if (bind(rx, (struct sockaddr *)&a, sizeof(a)) < 0 ||
	    getsockname(rx, (struct sockaddr *)&dst, &alen) < 0)
		goto fail;
	if (sendto(tx, "c", 1, 0, (struct sockaddr *)&dst, sizeof(dst)) != 1 ||
	    recv(rx, data, sizeof(data), 0) != 1)
		goto fail;
	if (ioctl(rx, SIOCGSTAMPNS, &ts) < 0 ||
	    ioctl(rx, SIOCGSTAMPNS, &ts2) < 0)
		goto fail;
	out->udp_ioctl1_sec = ts.tv_sec;
	out->udp_ioctl1_nsec = ts.tv_nsec;
	out->udp_ioctl2_sec = ts2.tv_sec;
	out->udp_ioctl2_nsec = ts2.tv_nsec;
	close(rx);
	close(tx);
	rx = tx = -1;

	/* 4. TCP loopback: SO_TIMESTAMPNS + SO_TIMESTAMPING (tcp_recv_timestamp) */
	ls = socket(AF_INET, SOCK_STREAM, 0);
	cs = socket(AF_INET, SOCK_STREAM, 0);
	if (ls < 0 || cs < 0)
		goto fail;
	alen = sizeof(dst);
	if (bind(ls, (struct sockaddr *)&a, sizeof(a)) < 0 ||
	    listen(ls, 1) < 0 ||
	    getsockname(ls, (struct sockaddr *)&dst, &alen) < 0 ||
	    connect(cs, (struct sockaddr *)&dst, sizeof(dst)) < 0)
		goto fail;
	as = accept(ls, NULL, NULL);
	if (as < 0)
		goto fail;
	if (setsockopt(as, SOL_SOCKET, SO_TIMESTAMPNS, &one, sizeof(one)) < 0)
		goto fail;
	tsflags = SOF_TIMESTAMPING_SOFTWARE | SOF_TIMESTAMPING_RX_SOFTWARE;
	if (setsockopt(as, SOL_SOCKET, SO_TIMESTAMPING, &tsflags, sizeof(tsflags)) < 0)
		goto fail;
	if (send(cs, "tcp!", 4, 0) != 4)
		goto fail;
	memset(&msg, 0, sizeof(msg));
	msg.msg_iov = &iov;
	msg.msg_iovlen = 1;
	msg.msg_control = cbuf;
	msg.msg_controllen = sizeof(cbuf);
	if (recvmsg(as, &msg, 0) <= 0)
		goto fail;
	got = extract_cmsg_ts(&msg, NULL, &ts, &tsing);
	if ((got & 6) != 6)
		goto fail;
	out->tcp_tsns_sec = ts.tv_sec;
	out->tcp_tsing_sec = tsing.tv_sec;
	close(as);
	close(cs);
	close(ls);
	as = cs = ls = -1;

	/* 5. AF_UNIX SOCK_DGRAM: SO_TIMESTAMPNS */
	if (socketpair(AF_UNIX, SOCK_DGRAM, 0, sv) < 0)
		goto fail;
	if (setsockopt(sv[0], SOL_SOCKET, SO_TIMESTAMPNS, &one, sizeof(one)) < 0)
		goto fail;
	if (send(sv[1], "u", 1, 0) != 1)
		goto fail;
	memset(&msg, 0, sizeof(msg));
	msg.msg_iov = &iov;
	msg.msg_iovlen = 1;
	msg.msg_control = cbuf;
	msg.msg_controllen = sizeof(cbuf);
	if (recvmsg(sv[0], &msg, 0) != 1 ||
	    !(extract_cmsg_ts(&msg, NULL, &ts, NULL) & 2))
		goto fail;
	out->unix_tsns_sec = ts.tv_sec;
	close(sv[0]);
	close(sv[1]);
	return 0;

fail:
	if (rx >= 0) close(rx);
	if (tx >= 0) close(tx);
	if (as >= 0) close(as);
	if (cs >= 0) close(cs);
	if (ls >= 0) close(ls);
	if (sv[0] >= 0) close(sv[0]);
	if (sv[1] >= 0) close(sv[1]);
	return -1;
}

static long long rtc_tm_to_epoch(const struct rtc_time *rtm)
{
	struct tm t;

	memset(&t, 0, sizeof(t));
	t.tm_sec = rtm->tm_sec;
	t.tm_min = rtm->tm_min;
	t.tm_hour = rtm->tm_hour;
	t.tm_mday = rtm->tm_mday;
	t.tm_mon = rtm->tm_mon;
	t.tm_year = rtm->tm_year;
	return (long long)timegm(&t);
}

static int read_proc_rtc_epoch(long long *epoch_out)
{
	FILE *f = fopen("/proc/driver/rtc", "r");
	char line[128];
	int y = -1, m = -1, d = -1, H = -1, M = -1, S = -1;
	struct tm t;

	if (!f)
		return -1;
	while (fgets(line, sizeof(line), f)) {
		if (sscanf(line, "rtc_date : %d-%d-%d", &y, &m, &d) == 3)
			continue;
		if (sscanf(line, "rtc_time : %d:%d:%d", &H, &M, &S) == 3)
			continue;
	}
	fclose(f);
	if (y < 1970 || m < 1 || d < 1 || H < 0 || M < 0 || S < 0)
		return -1;
	memset(&t, 0, sizeof(t));
	t.tm_year = y - 1900;
	t.tm_mon = m - 1;
	t.tm_mday = d;
	t.tm_hour = H;
	t.tm_min = M;
	t.tm_sec = S;
	*epoch_out = (long long)timegm(&t);
	return 0;
}

static int read_sysfs_rtc_epoch(long long *epoch_out)
{
	FILE *f = fopen("/sys/class/rtc/rtc0/since_epoch", "r");
	long long v = 0;
	int ok;

	if (!f)
		return -1;
	ok = (fscanf(f, "%lld", &v) == 1);
	fclose(f);
	if (!ok)
		return -1;
	*epoch_out = v;
	return 0;
}

static int timex_is_scrubbed(const struct timex *tx)
{
	return tx->offset == 0 && tx->freq == 0 && tx->maxerror == 0 &&
	       tx->esterror == 0 && tx->status == 0 && tx->constant == 0 &&
	       tx->precision == 0 && tx->tolerance == 0 && tx->tai == 0 &&
	       tx->ppsfreq == 0 && tx->jitter == 0 && tx->shift == 0 &&
	       tx->stabil == 0 && tx->jitcnt == 0 && tx->calcnt == 0 &&
	       tx->errcnt == 0 && tx->stbcnt == 0 && tx->tick == 10000;
}

struct shield_sample {
	int err;
	long long rt_vdso_sec;
	long long rt_sys_sec;
	long long tai_vdso_sec;
	long long tai_sys_sec;
	long long tai_nsleep_ms;
	int adj_ret;
	int adj_scrubbed;
	long long adj_sec;
	long long adj_freq;
	int adj_tai;
	int cadj_ret;
	int cadj_scrubbed;
	long long cadj_sec;
	int ssread_ret;
	int ssread_scrubbed;
	long long ssread_sec;
	int bypass_eperm;
	int freq_eperm;
	int tai_eperm;
	int badadj_einval;
	struct sock_ts_sample sock;
	long long rtc_sec;
	int rtc_alm_ok;
	long long rtc_alm_sec;
	int rtc_set_eperm;
	int rtc_wkalm_set_eperm;
	long long sysfs_rtc_sec;
	long long proc_rtc_sec;
};

static int restore_host_timex(const struct timex *saved)
{
	struct timex tx;
	int r1, r2;

	memset(&tx, 0, sizeof(tx));
	tx.modes = ADJ_FREQUENCY | ADJ_MAXERROR | ADJ_ESTERROR | ADJ_TIMECONST;
	tx.freq = saved->freq;
	tx.maxerror = saved->maxerror;
	tx.esterror = saved->esterror;
	tx.constant = (saved->status & STA_NANO) ? saved->constant :
		      (saved->constant >= 4 ? saved->constant - 4 : 0);
	r1 = adjtimex(&tx);

	memset(&tx, 0, sizeof(tx));
	tx.modes = ADJ_TAI;
	tx.constant = saved->tai;
	r2 = adjtimex(&tx);
	return (r1 >= 0 && r2 >= 0) ? 0 : -1;
}

static int timens_shield_test(long long offset_sec)
{
	vdso_clock_gettime_fn v_cgt = vdso_lookup("__vdso_clock_gettime");
	struct timex saved_tx, seed_tx, host_tx, host_tx_after;
	struct timespec h_rt, h_tai, h_rt_after, h_tai_after;
	struct sock_ts_sample host_sock, host_sock_after;
	struct rtc_time h_rtc_tm, h_rtc_after_tm;
	struct rtc_wkalrm h_wkalm;
	long long host_rtc_sec = 0, host_rtc_after_sec = 0;
	long long host_alm_sec = 0, host_sysfs_rtc = 0, host_proc_rtc = 0;
	int host_alm_ok = 0, rfd = -1, keeper = -1;
	int pipefd[2];
	pid_t pid;
	struct shield_sample s;
	int status = 0, ret = 1, seeded = 0;
	char buf[64];

	if (!v_cgt) {
		fprintf(stderr, "reason: vDSO __vdso_clock_gettime not found\n");
		return 1;
	}

	memset(&saved_tx, 0, sizeof(saved_tx));
	if (adjtimex(&saved_tx) < 0) {
		perror("adjtimex save");
		return 1;
	}

	/* Seed recognizable host NTP discipline state to verify scrubbing. */
	memset(&seed_tx, 0, sizeof(seed_tx));
	seed_tx.modes = ADJ_FREQUENCY | ADJ_MAXERROR | ADJ_ESTERROR | ADJ_TIMECONST;
	seed_tx.freq = 123456;
	seed_tx.maxerror = 777777;
	seed_tx.esterror = 333333;
	seed_tx.constant = 6;
	if (adjtimex(&seed_tx) < 0) {
		perror("adjtimex seed");
		return 1;
	}
	seeded = 1;

	/* ADJ_TAI takes its value from timex.constant in Linux's adjtimex ABI. */
	memset(&seed_tx, 0, sizeof(seed_tx));
	seed_tx.modes = ADJ_TAI;
	seed_tx.constant = 37;
	if (adjtimex(&seed_tx) < 0) {
		perror("adjtimex seed tai");
		goto out;
	}

	memset(&host_tx, 0, sizeof(host_tx));
	if (adjtimex(&host_tx) < 0 ||
	    llabs((long long)host_tx.freq - 123456LL) > 10 ||
	    host_tx.maxerror < 777777 || host_tx.maxerror > 800000 ||
	    host_tx.esterror != 333333 || host_tx.constant < 6 ||
	    host_tx.tai != 37) {
		fprintf(stderr, "reason: init_time_ns adjtimex did not observe seeded host NTP state (freq=%ld maxerr=%ld esterr=%ld const=%ld tai=%d)\n",
			host_tx.freq, host_tx.maxerror, host_tx.esterror,
			host_tx.constant, host_tx.tai);
		goto out;
	}

	if (v_cgt(CLOCK_REALTIME, &h_rt) != 0 ||
	    v_cgt(CLOCK_TAI, &h_tai) != 0)
		goto out;
	if (llabs(((long long)h_tai.tv_sec - (long long)h_rt.tv_sec) - 37) > 1) {
		fprintf(stderr, "reason: host CLOCK_TAI - CLOCK_REALTIME != 37 (%lld)\n",
			(long long)h_tai.tv_sec - (long long)h_rt.tv_sec);
		goto out;
	}

	keeper = keep_rx_timestamps();
	if (keeper < 0) {
		fprintf(stderr, "reason: received packets get no time stamps\n");
		goto out;
	}
	if (probe_sock_timestamps(&host_sock) != 0) {
		fprintf(stderr, "reason: init_time_ns socket timestamp probe failed\n");
		goto out;
	}
	if (llabs(host_sock.udp_ts_sec - (long long)h_rt.tv_sec) > 2 ||
	    llabs(host_sock.udp_tsns_sec - (long long)h_rt.tv_sec) > 2 ||
	    llabs(host_sock.udp_rx_tsing_sec - (long long)h_rt.tv_sec) > 2 ||
	    llabs(host_sock.udp_tx_tsing_sec - (long long)h_rt.tv_sec) > 2 ||
	    llabs(host_sock.udp_ioctl1_sec - (long long)h_rt.tv_sec) > 2 ||
	    llabs(host_sock.tcp_tsns_sec - (long long)h_rt.tv_sec) > 2 ||
	    llabs(host_sock.tcp_tsing_sec - (long long)h_rt.tv_sec) > 2 ||
	    llabs(host_sock.unix_tsns_sec - (long long)h_rt.tv_sec) > 2 ||
	    host_sock.udp_peek_sec != host_sock.udp_real_sec ||
	    host_sock.udp_peek_nsec != host_sock.udp_real_nsec ||
	    host_sock.udp_ioctl1_sec != host_sock.udp_ioctl2_sec ||
	    host_sock.udp_ioctl1_nsec != host_sock.udp_ioctl2_nsec) {
		fprintf(stderr, "reason: init_time_ns socket timestamps out of range\n");
		goto out;
	}

	/* Read host /dev/rtc0, sysfs, procfs, and close /dev/rtc0 before forking. */
	rfd = open("/dev/rtc0", O_RDONLY);
	if (rfd < 0) {
		perror("open /dev/rtc0 host");
		goto out;
	}
	if (ioctl(rfd, RTC_RD_TIME, &h_rtc_tm) < 0) {
		perror("RTC_RD_TIME host");
		close(rfd);
		goto out;
	}
	host_rtc_sec = rtc_tm_to_epoch(&h_rtc_tm);
	memset(&h_wkalm, 0, sizeof(h_wkalm));
	if (ioctl(rfd, RTC_WKALM_RD, &h_wkalm) == 0 && h_wkalm.time.tm_year >= 70) {
		host_alm_sec = rtc_tm_to_epoch(&h_wkalm.time);
		host_alm_ok = 1;
	}
	close(rfd);
	rfd = -1;

	if (read_sysfs_rtc_epoch(&host_sysfs_rtc) != 0 ||
	    read_proc_rtc_epoch(&host_proc_rtc) != 0) {
		fprintf(stderr, "reason: init_time_ns sysfs/proc RTC read failed\n");
		goto out;
	}

	if (pipe(pipefd) != 0)
		goto out;
	if (unshare(CLONE_NEWTIME) != 0) {
		perror("unshare(CLONE_NEWTIME)");
		close(pipefd[0]);
		close(pipefd[1]);
		goto out;
	}
	snprintf(buf, sizeof(buf), "realtime %lld 0\n", offset_sec);
	{
		int ofd = open("/proc/self/timens_offsets", O_WRONLY);
		ssize_t nw = -1;

		if (ofd >= 0) {
			nw = write(ofd, buf, strlen(buf));
			close(ofd);
		}
		if (ofd < 0 || nw != (ssize_t)strlen(buf)) {
			perror("write /proc/self/timens_offsets");
			close(pipefd[0]);
			close(pipefd[1]);
			goto out;
		}
	}

	pid = fork();
	if (pid < 0) {
		close(pipefd[0]);
		close(pipefd[1]);
		goto out;
	}
	if (pid == 0) {
		struct timespec c_rt, c_rt_sys, c_tai, c_tai_sys, target;
		struct timex tx;
		struct rtc_time rtm;
		struct rtc_wkalrm wkalm;
		long long t0, t1;
		int fd;

		close(pipefd[0]);
		memset(&s, 0, sizeof(s));
		s.err = 1;

		if (v_cgt(CLOCK_REALTIME, &c_rt) == 0 &&
		    syscall(SYS_clock_gettime, CLOCK_REALTIME, &c_rt_sys) == 0 &&
		    v_cgt(CLOCK_TAI, &c_tai) == 0 &&
		    syscall(SYS_clock_gettime, CLOCK_TAI, &c_tai_sys) == 0) {
			s.rt_vdso_sec = c_rt.tv_sec;
			s.rt_sys_sec = c_rt_sys.tv_sec;
			s.tai_vdso_sec = c_tai.tv_sec;
			s.tai_sys_sec = c_tai_sys.tv_sec;

			/* Absolute CLOCK_TAI nanosleep (+50 ms) */
			target = c_tai;
			target.tv_nsec += 50000000L;
			if (target.tv_nsec >= 1000000000L) {
				target.tv_sec += 1;
				target.tv_nsec -= 1000000000L;
			}
			t0 = mono_ms_now();
			if (syscall(SYS_clock_nanosleep, CLOCK_TAI,
				    TIMER_ABSTIME, &target, NULL) == 0) {
				t1 = mono_ms_now();
				s.tai_nsleep_ms = t1 - t0;
			}

			/* adjtimex(modes=0) scrubbed read */
			memset(&tx, 0, sizeof(tx));
			s.adj_ret = adjtimex(&tx);
			s.adj_scrubbed = timex_is_scrubbed(&tx);
			s.adj_sec = tx.time.tv_sec;
			s.adj_freq = tx.freq;
			s.adj_tai = tx.tai;

			/* clock_adjtime(CLOCK_REALTIME, modes=0) scrubbed read */
			memset(&tx, 0, sizeof(tx));
			s.cadj_ret = (int)syscall(SYS_clock_adjtime, CLOCK_REALTIME, &tx);
			s.cadj_scrubbed = timex_is_scrubbed(&tx);
			s.cadj_sec = tx.time.tv_sec;

			/* adjtimex(ADJ_OFFSET_SS_READ) scrubbed read */
			memset(&tx, 0, sizeof(tx));
			tx.modes = ADJ_OFFSET_SS_READ;
			s.ssread_ret = adjtimex(&tx);
			s.ssread_scrubbed = timex_is_scrubbed(&tx);
			s.ssread_sec = tx.time.tv_sec;

			/* Mutating and combined bypass modes must be rejected */
			memset(&tx, 0, sizeof(tx));
			tx.modes = ADJ_OFFSET_SS_READ | ADJ_SETOFFSET;
			tx.time.tv_sec = 5;
			if (adjtimex(&tx) == -1 && errno == EPERM)
				s.bypass_eperm = 1;

			memset(&tx, 0, sizeof(tx));
			tx.modes = ADJ_FREQUENCY;
			tx.freq = 1000;
			if (adjtimex(&tx) == -1 && errno == EPERM)
				s.freq_eperm = 1;

			memset(&tx, 0, sizeof(tx));
			tx.modes = ADJ_TAI;
			tx.tai = 10;
			if (adjtimex(&tx) == -1 && errno == EPERM)
				s.tai_eperm = 1;

			memset(&tx, 0, sizeof(tx));
			tx.modes = 0x8000;
			if (adjtimex(&tx) == -1 && errno == EINVAL)
				s.badadj_einval = 1;

			/* Socket software wall-clock timestamps */
			if (probe_sock_timestamps(&s.sock) == 0) {
				/* /dev/rtc0 read isolation + write denial */
				fd = open("/dev/rtc0", O_RDWR);
				if (fd < 0)
					fd = open("/dev/rtc0", O_RDONLY);
				if (fd >= 0) {
					if (ioctl(fd, RTC_RD_TIME, &rtm) == 0) {
						s.rtc_sec = rtc_tm_to_epoch(&rtm);
						if (ioctl(fd, RTC_SET_TIME, &rtm) == -1 &&
						    errno == EPERM)
							s.rtc_set_eperm = 1;
					}
					memset(&wkalm, 0, sizeof(wkalm));
					if (ioctl(fd, RTC_WKALM_RD, &wkalm) == 0 &&
					    wkalm.time.tm_year >= 70) {
						s.rtc_alm_sec = rtc_tm_to_epoch(&wkalm.time);
						s.rtc_alm_ok = 1;
					}
					if (ioctl(fd, RTC_WKALM_SET, &wkalm) == -1 &&
					    errno == EPERM)
						s.rtc_wkalm_set_eperm = 1;
					close(fd);
				}
				if (read_sysfs_rtc_epoch(&s.sysfs_rtc_sec) == 0 &&
				    read_proc_rtc_epoch(&s.proc_rtc_sec) == 0)
					s.err = 0;
			}
		}

		if (write(pipefd[1], &s, sizeof(s)) != sizeof(s))
			_exit(1);
		close(pipefd[1]);
		_exit(s.err);
	}

	close(pipefd[1]);
	if (read(pipefd[0], &s, sizeof(s)) != sizeof(s)) {
		close(pipefd[0]);
		waitpid(pid, &status, 0);
		fprintf(stderr, "reason: short read from timens-shield child\n");
		goto out;
	}
	close(pipefd[0]);
	if (waitpid(pid, &status, 0) != pid || !WIFEXITED(status) ||
	    WEXITSTATUS(status) != 0 || s.err != 0) {
		fprintf(stderr, "reason: timens-shield child failed\n");
		goto out;
	}

	/* Verify init_time_ns remained completely unchanged after child ran. */
	memset(&host_tx_after, 0, sizeof(host_tx_after));
	if (adjtimex(&host_tx_after) < 0 ||
	    host_tx_after.freq != host_tx.freq ||
	    host_tx_after.maxerror < host_tx.maxerror ||
	    host_tx_after.maxerror > 800000 ||
	    host_tx_after.esterror != host_tx.esterror ||
	    host_tx_after.constant != host_tx.constant ||
	    host_tx_after.tai != 37) {
		fprintf(stderr, "reason: host NTP state mutated by warped timens (freq=%ld maxerr=%ld esterr=%ld const=%ld tai=%d)\n",
			host_tx_after.freq, host_tx_after.maxerror,
			host_tx_after.esterror, host_tx_after.constant,
			host_tx_after.tai);
		goto out;
	}
	if (v_cgt(CLOCK_REALTIME, &h_rt_after) != 0 ||
	    v_cgt(CLOCK_TAI, &h_tai_after) != 0 ||
	    llabs((long long)h_rt_after.tv_sec - (long long)h_rt.tv_sec) > 5 ||
	    llabs((long long)h_tai_after.tv_sec - (long long)h_tai.tv_sec) > 5) {
		fprintf(stderr, "reason: host CLOCK_REALTIME/CLOCK_TAI shifted\n");
		goto out;
	}
	if (probe_sock_timestamps(&host_sock_after) != 0 ||
	    llabs(host_sock_after.udp_tsns_sec - (long long)h_rt_after.tv_sec) > 2) {
		fprintf(stderr, "reason: host socket timestamps shifted\n");
		goto out;
	}
	rfd = open("/dev/rtc0", O_RDONLY);
	if (rfd < 0 || ioctl(rfd, RTC_RD_TIME, &h_rtc_after_tm) < 0) {
		if (rfd >= 0) close(rfd);
		fprintf(stderr, "reason: post-child host RTC_RD_TIME failed\n");
		goto out;
	}
	close(rfd);
	rfd = -1;
	host_rtc_after_sec = rtc_tm_to_epoch(&h_rtc_after_tm);
	if (llabs(host_rtc_after_sec - host_rtc_sec) > 5) {
		fprintf(stderr, "reason: host /dev/rtc0 shifted (%lld -> %lld)\n",
			host_rtc_sec, host_rtc_after_sec);
		goto out;
	}

	/* Validate CLOCK_TAI alignment in warped child */
	if (llabs(s.tai_vdso_sec - s.tai_sys_sec) > 1 ||
	    llabs((s.tai_vdso_sec - (long long)h_tai_after.tv_sec) - offset_sec) > 2 ||
	    llabs((s.tai_vdso_sec - s.rt_vdso_sec) - 37) > 1 ||
	    s.tai_nsleep_ms < 20 || s.tai_nsleep_ms > 1000) {
		fprintf(stderr, "reason: warped CLOCK_TAI mismatch (tai=%lld rt=%lld host_tai=%lld nsleep=%lld)\n",
			s.tai_vdso_sec, s.rt_vdso_sec, (long long)h_tai_after.tv_sec, s.tai_nsleep_ms);
		goto out;
	}

	/* Validate adjtimex / clock_adjtime scrubbing & EPERM rejections */
	if (s.adj_ret != TIME_OK || !s.adj_scrubbed ||
	    llabs((s.adj_sec - (long long)h_rt_after.tv_sec) - offset_sec) > 2 ||
	    s.cadj_ret != TIME_OK || !s.cadj_scrubbed ||
	    llabs((s.cadj_sec - (long long)h_rt_after.tv_sec) - offset_sec) > 2 ||
	    s.ssread_ret != TIME_OK || !s.ssread_scrubbed ||
	    llabs((s.ssread_sec - (long long)h_rt_after.tv_sec) - offset_sec) > 2 ||
	    !s.bypass_eperm || !s.freq_eperm || !s.tai_eperm || !s.badadj_einval) {
		fprintf(stderr, "reason: adjtimex shielding failed (adj=%d/%d cadj=%d/%d ss=%d/%d eperm=%d/%d/%d einval=%d)\n",
			s.adj_ret, s.adj_scrubbed, s.cadj_ret, s.cadj_scrubbed,
			s.ssread_ret, s.ssread_scrubbed, s.bypass_eperm,
			s.freq_eperm, s.tai_eperm, s.badadj_einval);
		goto out;
	}

	/* Validate socket software wall-clock timestamps in warped child */
	if (llabs((s.sock.udp_ts_sec - (long long)h_rt_after.tv_sec) - offset_sec) > 2 ||
	    llabs((s.sock.udp_tsns_sec - (long long)h_rt_after.tv_sec) - offset_sec) > 2 ||
	    llabs((s.sock.udp_rx_tsing_sec - (long long)h_rt_after.tv_sec) - offset_sec) > 2 ||
	    llabs((s.sock.udp_tx_tsing_sec - (long long)h_rt_after.tv_sec) - offset_sec) > 2 ||
	    llabs((s.sock.udp_ioctl1_sec - (long long)h_rt_after.tv_sec) - offset_sec) > 2 ||
	    llabs((s.sock.tcp_tsns_sec - (long long)h_rt_after.tv_sec) - offset_sec) > 2 ||
	    llabs((s.sock.tcp_tsing_sec - (long long)h_rt_after.tv_sec) - offset_sec) > 2 ||
	    llabs((s.sock.unix_tsns_sec - (long long)h_rt_after.tv_sec) - offset_sec) > 2 ||
	    s.sock.udp_peek_sec != s.sock.udp_real_sec ||
	    s.sock.udp_peek_nsec != s.sock.udp_real_nsec ||
	    s.sock.udp_ioctl1_sec != s.sock.udp_ioctl2_sec ||
	    s.sock.udp_ioctl1_nsec != s.sock.udp_ioctl2_nsec) {
		fprintf(stderr, "reason: warped socket timestamps mismatch (host=%lld off=%lld udp=%lld udpns=%lld rxts=%lld txts=%lld ioctl=%lld tcpns=%lld tcpts=%lld unix=%lld)\n",
			(long long)h_rt_after.tv_sec, offset_sec,
			s.sock.udp_ts_sec, s.sock.udp_tsns_sec,
			s.sock.udp_rx_tsing_sec, s.sock.udp_tx_tsing_sec,
			s.sock.udp_ioctl1_sec, s.sock.tcp_tsns_sec,
			s.sock.tcp_tsing_sec, s.sock.unix_tsns_sec);
		goto out;
	}

	/* Validate /dev/rtc0, sysfs, and /proc/driver/rtc isolation */
	if (llabs((s.rtc_sec - host_rtc_after_sec) - offset_sec) > 3 ||
	    llabs((s.sysfs_rtc_sec - host_sysfs_rtc) - offset_sec) > 3 ||
	    llabs((s.proc_rtc_sec - host_proc_rtc) - offset_sec) > 3 ||
	    !s.rtc_set_eperm || !s.rtc_wkalm_set_eperm) {
		fprintf(stderr, "reason: warped RTC mismatch (host=%lld child=%lld sysfs=%lld proc=%lld eperm=%d/%d)\n",
			host_rtc_after_sec, s.rtc_sec, s.sysfs_rtc_sec,
			s.proc_rtc_sec, s.rtc_set_eperm, s.rtc_wkalm_set_eperm);
		goto out;
	}
	if (host_alm_ok && s.rtc_alm_ok &&
	    llabs((s.rtc_alm_sec - host_alm_sec) - offset_sec) > 3) {
		fprintf(stderr, "reason: warped RTC_WKALM_RD mismatch (host=%lld child=%lld off=%lld)\n",
			host_alm_sec, s.rtc_alm_sec, offset_sec);
		goto out;
	}

	printf("ok timens-shield offset=%lld host_rt=%lld host_tai=%lld child_rt=%lld child_tai=%lld tai_nsleep_ms=%lld host_ntp_freq=%ld host_ntp_tai=%d child_ntp_freq=%lld child_ntp_tai=%d adj_sec=%lld cadj_sec=%lld ssread_sec=%lld bypass_eperm=1 host_udp_tsns=%lld child_udp_ts=%lld child_udp_tsns=%lld child_rx_tsing=%lld child_tx_tsing=%lld child_siocgstampns=%lld child_tcp_tsns=%lld child_tcp_tsing=%lld child_unix_tsns=%lld host_rtc=%lld child_rtc=%lld child_sysfs_rtc=%lld child_proc_rtc=%lld rtc_eperm=1\n",
	       offset_sec,
	       (long long)h_rt_after.tv_sec,
	       (long long)h_tai_after.tv_sec,
	       s.rt_vdso_sec,
	       s.tai_vdso_sec,
	       s.tai_nsleep_ms,
	       host_tx_after.freq,
	       host_tx_after.tai,
	       s.adj_freq,
	       s.adj_tai,
	       s.adj_sec,
	       s.cadj_sec,
	       s.ssread_sec,
	       host_sock_after.udp_tsns_sec,
	       s.sock.udp_ts_sec,
	       s.sock.udp_tsns_sec,
	       s.sock.udp_rx_tsing_sec,
	       s.sock.udp_tx_tsing_sec,
	       s.sock.udp_ioctl1_sec,
	       s.sock.tcp_tsns_sec,
	       s.sock.tcp_tsing_sec,
	       s.sock.unix_tsns_sec,
	       host_rtc_after_sec,
	       s.rtc_sec,
	       s.sysfs_rtc_sec,
	       s.proc_rtc_sec);
	fflush(stdout);
	ret = 0;

out:
	if (keeper >= 0)
		close(keeper);
	if (seeded)
		restore_host_timex(&saved_tx);
	return ret;
}

static int tcp_ts_echo(int port)
{
	struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(port) };
	int one = 1, s, c;
	char buf[256];
	ssize_t n;

	s = socket(AF_INET, SOCK_STREAM, 0);
	if (s < 0)
		return 1;
	setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	if (bind(s, (struct sockaddr *)&a, sizeof(a)) || listen(s, 1)) {
		close(s);
		return 1;
	}
	c = accept(s, NULL, NULL);
	close(s);
	if (c < 0)
		return 1;
	setsockopt(c, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
	while ((n = read(c, buf, sizeof(buf))) > 0) {
		ssize_t done = 0, put;

		while (done < n) {
			put = write(c, buf + done, (size_t)(n - done));
			if (put <= 0) {
				close(c);
				return 1;
			}
			done += put;
		}
	}
	close(c);
	return n < 0;
}

static int write_text_file(const char *path, const char *val)
{
	int fd = open(path, O_WRONLY);
	size_t len = strlen(val);
	ssize_t n;

	if (fd < 0)
		return -1;
	n = write(fd, val, len);
	close(fd);
	return n == (ssize_t)len ? 0 : -1;
}

static int tcp_ts_pace(const char *address, int port, int count,
		       int interval_ms, const char *flip_path)
{
	struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(port) };
	int s = -1, tries, one = 1, i;

	if (inet_pton(AF_INET, address, &a.sin_addr) != 1)
		return 1;
	for (tries = 0; tries < 50; tries++) {
		s = socket(AF_INET, SOCK_STREAM, 0);
		if (s < 0)
			return 1;
		if (!connect(s, (struct sockaddr *)&a, sizeof(a)))
			break;
		close(s);
		s = -1;
		usleep(100000);
	}
	if (s < 0)
		return 1;
	setsockopt(s, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

	for (i = 0; i < count; i++) {
		char tx[64], rx[64];
		struct timespec slp;
		size_t got = 0;

		if (strcmp(flip_path, "-") != 0) {
			if (i == count / 3 && write_text_file(flip_path, "-50000\n") != 0) {
				close(s);
				return 1;
			}
			if (i == (2 * count) / 3 && write_text_file(flip_path, "0\n") != 0) {
				close(s);
				return 1;
			}
		}

		memset(tx, 0, sizeof(tx));
		snprintf(tx, sizeof(tx), "tcp-ts-warp-probe-%04d", i);
		if (write(s, tx, sizeof(tx)) != (ssize_t)sizeof(tx)) {
			close(s);
			return 1;
		}
		while (got < sizeof(rx)) {
			ssize_t n = read(s, rx + got, sizeof(rx) - got);

			if (n <= 0) {
				close(s);
				return 1;
			}
			got += (size_t)n;
		}
		if (memcmp(tx, rx, sizeof(tx)) != 0) {
			close(s);
			return 1;
		}
		if (i + 1 < count) {
			slp.tv_sec = interval_ms / 1000;
			slp.tv_nsec = (long)(interval_ms % 1000) * 1000000L;
			clock_nanosleep(CLOCK_MONOTONIC, 0, &slp, NULL);
		}
	}
	close(s);
	return 0;
}

static int parse_tcp_tsopt(const uint8_t *opts, size_t optlen,
			   uint32_t *tsval, uint32_t *tsecr)
{
	size_t off = 0;

	while (off < optlen) {
		uint8_t kind = opts[off];

		if (kind == 0)
			break;
		if (kind == 1) {
			off++;
			continue;
		}
		if (off + 1 >= optlen)
			break;
		uint8_t len = opts[off + 1];

		if (len < 2 || off + len > optlen)
			break;
		if (kind == 8 && len == 10) {
			uint32_t v, e;

			memcpy(&v, opts + off + 2, 4);
			memcpy(&e, opts + off + 6, 4);
			*tsval = ntohl(v);
			*tsecr = ntohl(e);
			return 1;
		}
		off += len;
	}
	return 0;
}

struct ts_sample {
	long long ns;
	uint32_t tsval;
};

static long long calc_rate_ppm(const struct ts_sample *a, const struct ts_sample *b)
{
	long long dt_us = (b->ns - a->ns) / 1000LL;
	int32_t d_tsval = (int32_t)(b->tsval - a->tsval);

	if (dt_us <= 0)
		return 0;
	return ((long long)d_tsval * 1000LL - dt_us) * 1000000LL / dt_us;
}

static int tcp_ts_bulk(const char *address, int port, long long total_bytes,
		       const char *flip_path, const char *flip1,
		       const char *flip2)
{
	struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(port) };
	char buf[16384];
	int s = -1, tries, flipped1 = 0, flipped2 = 0;
	long long sent = 0;

	if (inet_pton(AF_INET, address, &a.sin_addr) != 1)
		return 1;
	memset(buf, 'A', sizeof(buf));
	for (tries = 0; tries < 50; tries++) {
		s = socket(AF_INET, SOCK_STREAM, 0);
		if (s < 0)
			return 1;
		if (!connect(s, (struct sockaddr *)&a, sizeof(a)))
			break;
		close(s);
		s = -1;
		usleep(100000);
	}
	if (s < 0)
		return 1;

	while (sent < total_bytes) {
		size_t chunk = sizeof(buf);
		ssize_t n;

		if ((long long)chunk > total_bytes - sent)
			chunk = (size_t)(total_bytes - sent);
		if (strcmp(flip_path, "-") != 0) {
			if (!flipped1 && flip1 && strcmp(flip1, "-") != 0 &&
			    sent >= total_bytes / 3) {
				char line[32];

				snprintf(line, sizeof(line), "%s\n", flip1);
				if (write_text_file(flip_path, line) != 0) {
					close(s);
					return 1;
				}
				flipped1 = 1;
			}
			if (!flipped2 && flip2 && strcmp(flip2, "-") != 0 &&
			    sent >= (2 * total_bytes) / 3) {
				char line[32];

				snprintf(line, sizeof(line), "%s\n", flip2);
				if (write_text_file(flip_path, line) != 0) {
					close(s);
					return 1;
				}
				flipped2 = 1;
			}
		}
		n = write(s, buf, chunk);
		if (n <= 0) {
			close(s);
			return 1;
		}
		sent += n;
	}
	close(s);
	return 0;
}

static int tcp_ts_sniff(const char *iface, int port, int min_packets,
			int timeout_ms, const char *ready_path)
{
	struct sockaddr_ll sll;
	unsigned int ifidx;
	int s, got = 0, regressions = 0, have_first = 0, saw_fin = 0;
	uint32_t first_tsval = 0, last_tsval = 0, prev_tsval = 0;
	long long first_ns = 0, last_ns = 0, deadline_ms;
	struct ts_sample samples[256];
	int nsamples = 0;
	uint8_t frame[2048];

	ifidx = if_nametoindex(iface);
	if (!ifidx) {
		fprintf(stderr, "reason: unknown interface %s\n", iface);
		return 1;
	}
	s = socket(AF_PACKET, SOCK_RAW, htons(ETH_P_IP));
	if (s < 0) {
		fprintf(stderr, "reason: AF_PACKET socket failed: %s\n", strerror(errno));
		return 1;
	}
	memset(&sll, 0, sizeof(sll));
	sll.sll_family = AF_PACKET;
	sll.sll_protocol = htons(ETH_P_IP);
	sll.sll_ifindex = (int)ifidx;
	if (bind(s, (struct sockaddr *)&sll, sizeof(sll)) != 0) {
		fprintf(stderr, "reason: AF_PACKET bind failed: %s\n", strerror(errno));
		close(s);
		return 1;
	}
	if (strcmp(ready_path, "-") != 0) {
		int rfd = open(ready_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);

		if (rfd >= 0)
			close(rfd);
	}

	deadline_ms = mono_ms_now() + timeout_ms;
	while (1) {
		struct pollfd p = { .fd = s, .events = POLLIN };
		long long rem = deadline_ms - mono_ms_now();
		struct timespec ts;
		ssize_t n;

		if (rem <= 0)
			break;
		int pr = poll(&p, 1, (int)(rem > 250 ? 250 : rem));

		if (pr < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		if (pr == 0) {
			if (saw_fin && got >= min_packets)
				break;
			continue;
		}
		n = recv(s, frame, sizeof(frame), 0);
		if (n < (ssize_t)(sizeof(struct ethhdr) + sizeof(struct iphdr)))
			continue;
		const struct ethhdr *eth = (const struct ethhdr *)frame;

		if (eth->h_proto != htons(ETH_P_IP))
			continue;
		const struct iphdr *ip = (const struct iphdr *)(frame + sizeof(*eth));
		size_t ihl = (size_t)ip->ihl * 4;

		if (ip->version != 4 || ip->protocol != IPPROTO_TCP || ihl < sizeof(*ip))
			continue;
		if ((size_t)n < sizeof(*eth) + ihl + sizeof(struct tcphdr))
			continue;
		const struct tcphdr *th = (const struct tcphdr *)(frame + sizeof(*eth) + ihl);
		size_t thl = (size_t)th->doff * 4;

		if (thl < sizeof(*th) || (size_t)n < sizeof(*eth) + ihl + thl)
			continue;
		if (ntohs(th->dest) != port)
			continue;

		uint32_t tsval = 0, tsecr = 0;

		if (!parse_tcp_tsopt((const uint8_t *)(th + 1), thl - sizeof(*th),
				     &tsval, &tsecr))
			continue;

		clock_gettime(CLOCK_MONOTONIC, &ts);
		long long now_ns = (long long)ts.tv_sec * 1000000000LL + ts.tv_nsec;

		if (!have_first) {
			first_tsval = tsval;
			first_ns = now_ns;
			have_first = 1;
		} else {
			if ((int32_t)(tsval - prev_tsval) < 0)
				regressions++;
		}
		prev_tsval = tsval;
		last_tsval = tsval;
		last_ns = now_ns;
		if (nsamples < 256) {
			samples[nsamples].ns = now_ns;
			samples[nsamples].tsval = tsval;
			nsamples++;
		}
		got++;
		if (got <= 40 || th->fin)
			printf("pkt iface=%s idx=%d mono_ms=%lld flags=%s%s%s tsval=%u tsecr=%u\n",
			       iface, got, (now_ns - first_ns) / 1000000LL,
			       th->syn ? "S" : "", th->fin ? "F" : "", th->ack ? "A" : "",
			       tsval, tsecr);
		if (th->fin) {
			saw_fin = 1;
			if (got >= min_packets)
				break;
		}
	}
	close(s);

	long long dt_us = (last_ns - first_ns) / 1000LL;
	int32_t d_tsval = (int32_t)(last_tsval - first_tsval);
	long long rate_ppm = 0, seg1_ppm = 0, seg2_ppm = 0, seg3_ppm = 0;

	if (dt_us > 0)
		rate_ppm = ((long long)d_tsval * 1000LL - dt_us) * 1000000LL / dt_us;
	if (nsamples >= 20) {
		seg1_ppm = calc_rate_ppm(&samples[nsamples / 10],
					 &samples[(3 * nsamples) / 10]);
		seg2_ppm = calc_rate_ppm(&samples[(4 * nsamples) / 10],
					 &samples[(6 * nsamples) / 10]);
		seg3_ppm = calc_rate_ppm(&samples[(7 * nsamples) / 10],
					 &samples[(9 * nsamples) / 10]);
	}
	printf("summary iface=%s packets=%d regressions=%d dt_us=%lld d_tsval=%d rate_ppm=%lld seg1_ppm=%lld seg2_ppm=%lld seg3_ppm=%lld first_tsval=%u last_tsval=%u\n",
	       iface, got, regressions, dt_us, d_tsval, rate_ppm,
	       seg1_ppm, seg2_ppm, seg3_ppm, first_tsval, last_tsval);
	fflush(stdout);
	if (got < min_packets || regressions > 0 || dt_us <= 0)
		return 1;
	return 0;
}

static double seconds(clockid_t clock)
{
	struct timespec t;

	clock_gettime(clock, &t);
	return t.tv_sec + t.tv_nsec / 1e9;
}

static int join_group(const char *group)
{
	char path[256];
	int fd, failed;

	snprintf(path, sizeof(path), "%s/cgroup.procs", group);
	fd = open(path, O_WRONLY);
	if (fd < 0)
		return 1;
	failed = write(fd, "0", 1) != 1;
	close(fd);
	return failed;
}

/* A burst costs a penalty from about 8 ms on, so some are longer than that. */
static void burn(int ms)
{
	double end = seconds(CLOCK_PROCESS_CPUTIME_ID) + ms / 1e3;

	while (seconds(CLOCK_PROCESS_CPUTIME_ID) < end)
		;
}

static int set_policy(int policy)
{
	struct sched_param param = { .sched_priority = policy == SCHED_FIFO };

	return sched_setscheduler(0, policy, &param);
}

/*
 * Compute with the policy SCHED_DEADLINE. The kernel takes no such task that is
 * bound to some of the CPUs. A tenth of a CPU for each process is below what it
 * admits.
 */
static int burn_deadline(int ms, long cpus)
{
	struct sched_attr attr = {
		.size = sizeof(attr),
		.sched_policy = SCHED_DEADLINE,
		.sched_runtime = 10 * 1000 * 1000,
		.sched_deadline = 100 * 1000 * 1000,
		.sched_period = 100 * 1000 * 1000,
	};
	cpu_set_t set;
	long cpu;

	CPU_ZERO(&set);
	for (cpu = 0; cpu < cpus; cpu++)
		CPU_SET(cpu, &set);
	if (sched_setaffinity(0, sizeof(set), &set) || syscall(SYS_sched_setattr, 0, &attr, 0))
		return 1;
	burn(ms);
	return set_policy(SCHED_OTHER);
}

static int starve(int ms)
{
	pid_t child;

	if (set_policy(SCHED_IDLE))
		return 1;
	burn(ms);
	child = fork();
	if (child < 0 || (!child && set_policy(SCHED_OTHER)))
		return 1;
	if (child) {
		printf("%d\n", child);
		fflush(stdout);
	}
	for (;;)
		;
}

static int churn_one(double end, int groups, char **group)
{
	static const int policies[] = { SCHED_OTHER, SCHED_BATCH, SCHED_IDLE, SCHED_FIFO };
	long cpus = sysconf(_SC_NPROCESSORS_ONLN);
	int failed = 0, status;
	cpu_set_t set;
	pid_t child;

	srandom(getpid());
	while (!failed && seconds(CLOCK_MONOTONIC) < end) {
		burn(random() % 40);
		switch (random() % 8) {
		case 0:
			usleep(random() % 5000);
			break;
		case 1:
			sched_yield();
			break;
		case 2:
			CPU_ZERO(&set);
			CPU_SET(random() % cpus, &set);
			failed = sched_setaffinity(0, sizeof(set), &set);
			break;
		case 3:
			failed = set_policy(policies[random() % 4]);
			break;
		case 4:
			failed = setpriority(PRIO_PROCESS, 0, random() % 40 - 20);
			break;
		case 5:
			failed = join_group(group[random() % groups]);
			break;
		case 6:
			child = fork();
			if (!child) {
				burn(random() % 20);
				_exit(0);
			}
			failed = child < 0 || waitpid(child, &status, 0) != child || status;
			break;
		case 7:
			failed = burn_deadline(random() % 20, cpus);
			break;
		}
	}
	return failed;
}

static int churn(int duration, int groups, char **group)
{
	double end = seconds(CLOCK_MONOTONIC) + duration;
	int i, status, failed = 0;

	for (i = 0; i < 16; i++) {
		switch (fork()) {
		case -1:
			failed = 1;
			break;
		case 0:
			_exit(churn_one(end, groups, group));
		}
	}
	while (wait(&status) > 0)
		failed |= !!status;
	return failed;
}

int main(int argc, char **argv)
{
	if (argc >= 4 && !strcmp(argv[1], "churn"))
		return churn(atoi(argv[2]), argc - 3, argv + 3);
	if (argc == 3 && !strcmp(argv[1], "starve"))
		return starve(atoi(argv[2]));
	if (argc == 4 && !strcmp(argv[1], "waitfor"))
		return waitfor(argv[2], atoi(argv[3]));
	if (argc == 3 && !strcmp(argv[1], "memhog"))
		return memhog(atoi(argv[2]));
	if (argc == 4 && !strcmp(argv[1], "lock"))
		return hold(atoi(argv[2]), argv[3], 1);
	if (argc == 4 && !strcmp(argv[1], "fragment"))
		return hold(atoi(argv[2]), argv[3], 0);
	if (argc == 3 && !strcmp(argv[1], "pipes"))
		return pipes(atoi(argv[2]));
	if (argc == 3 && !strcmp(argv[1], "listen"))
		return receive(atoi(argv[2]));
	if (argc == 4 && !strcmp(argv[1], "send"))
		return transmit(argv[2], atoi(argv[3]));
	if (argc == 3 && !strcmp(argv[1], "udp-listen"))
		return udp_receive(atoi(argv[2]));
	if (argc == 4 && !strcmp(argv[1], "udp-send"))
		return udp_transmit(argv[2], atoi(argv[3]));
	if (argc == 6 && !strcmp(argv[1], "udp-gso-send"))
		return udp_gso_send(argv[2], atoi(argv[3]), atoi(argv[4]), atoi(argv[5]));
	if (argc == 4 && !strcmp(argv[1], "udp-gro-listen"))
		return udp_gro_listen(atoi(argv[2]), atoi(argv[3]));
	if (argc >= 3 && !strcmp(argv[1], "drop"))
		return drop(argv + 2);
	if (argc == 3 && !strcmp(argv[1], "timens-realtime"))
		return timens_realtime_test(strtoll(argv[2], NULL, 10));
	if (argc == 3 && !strcmp(argv[1], "timens-shield"))
		return timens_shield_test(strtoll(argv[2], NULL, 10));
	if (argc == 3 && !strcmp(argv[1], "tcp-ts-echo"))
		return tcp_ts_echo(atoi(argv[2]));
	if (argc == 7 && !strcmp(argv[1], "tcp-ts-pace"))
		return tcp_ts_pace(argv[2], atoi(argv[3]), atoi(argv[4]),
				   atoi(argv[5]), argv[6]);
	if (argc == 6 && !strcmp(argv[1], "tcp-ts-bulk"))
		return tcp_ts_bulk(argv[2], atoi(argv[3]),
				   strtoll(argv[4], NULL, 10), argv[5],
				   "-50000", "0");
	if (argc == 8 && !strcmp(argv[1], "tcp-ts-bulk"))
		return tcp_ts_bulk(argv[2], atoi(argv[3]),
				   strtoll(argv[4], NULL, 10), argv[5],
				   argv[6], argv[7]);
	if (argc == 7 && !strcmp(argv[1], "tcp-ts-sniff"))
		return tcp_ts_sniff(argv[2], atoi(argv[3]), atoi(argv[4]),
				    atoi(argv[5]), argv[6]);
	return 2;
}
