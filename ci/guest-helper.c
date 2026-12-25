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
 *   guest-helper listen PORT
 *	Copy one TCP connection to the standard output.
 *   guest-helper send ADDRESS PORT
 *	Copy the standard input to a TCP connection. The listener has five
 *	seconds to appear.
 *   guest-helper drop COMMAND [ARG]...
 *	Run COMMAND as a uid that cannot read a mode of 000.
 *   guest-helper timens-realtime OFFSET_SEC
 *	Verify per-time_namespace CLOCK_REALTIME offset via both direct vDSO
 *	and raw syscall, plus absolute CLOCK_REALTIME timers.
 *   guest-helper tcp-ts-echo PORT
 *	Accept one TCP connection and echo received bytes back.
 *   guest-helper tcp-ts-pace ADDRESS PORT COUNT INTERVAL_MS FLIP_PATH
 *	Send COUNT paced TCP payloads and verify echoed bytes. When FLIP_PATH
 *	is not "-", update that sysctl mid-connection to check monotonicity.
 *   guest-helper tcp-ts-sniff IFACE PORT MIN_PACKETS TIMEOUT_MS READY_PATH
 *	Capture live TCP packets destined to PORT on IFACE via AF_PACKET,
 *	verify non-decreasing TSval, and report measured TSval rate in ppm.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <linux/futex.h>
#include <linux/if_ether.h>
#include <linux/if_packet.h>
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
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/timerfd.h>
#include <sys/timex.h>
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

int main(int argc, char **argv)
{
	if (argc == 4 && !strcmp(argv[1], "waitfor"))
		return waitfor(argv[2], atoi(argv[3]));
	if (argc == 3 && !strcmp(argv[1], "memhog"))
		return memhog(atoi(argv[2]));
	if (argc == 3 && !strcmp(argv[1], "listen"))
		return receive(atoi(argv[2]));
	if (argc == 4 && !strcmp(argv[1], "send"))
		return transmit(argv[2], atoi(argv[3]));
	if (argc >= 3 && !strcmp(argv[1], "drop"))
		return drop(argv + 2);
	if (argc == 3 && !strcmp(argv[1], "timens-realtime"))
		return timens_realtime_test(strtoll(argv[2], NULL, 10));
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
