/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Ask an AF_UNIX datagram socket for SO_PASSCRED_THREAD and, when the
 * option is accepted, read SCM_CREDENTIALS_THREAD from one datagram sent
 * by a thread that is not the group leader.
 *
 * The option number is the asm-generic value. x86 uses that header.
 * The program does not include a kernel tree, so the same binary runs
 * on a kernel that does not have the option.
 */
#define _GNU_SOURCE

#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <unistd.h>

#define SO_PASSCRED_THREAD_NUM 88
#define SCM_CREDENTIALS_THREAD_NUM 0x06

struct sender {
	int fd;
	int send_byte;
	int tid;
	int pid;
	int sent;
};

static void die_line(const char *what)
{
	printf("FAIL  %s\n", what);
}

static int read_kind(char *kind, size_t kind_len)
{
	FILE *file;
	char line[4096];
	char *at;
	size_t n;

	file = fopen("/proc/cmdline", "r");
	if (!file)
		return -1;
	if (!fgets(line, sizeof(line), file)) {
		fclose(file);
		return -1;
	}
	fclose(file);
	at = strstr(line, "passcred.kernel=");
	if (!at)
		return -1;
	at += strlen("passcred.kernel=");
	n = 0;
	while (at[n] && at[n] != ' ' && at[n] != '\n' && n + 1 < kind_len) {
		kind[n] = at[n];
		n++;
	}
	kind[n] = '\0';
	if (strcmp(kind, "old") != 0 && strcmp(kind, "new") != 0)
		return -1;
	return 0;
}

static void *sender_thread(void *arg)
{
	struct sender *sender = arg;
	char byte = 't';

	sender->tid = (int)syscall(SYS_gettid);
	sender->pid = (int)getpid();
	if (sender->send_byte) {
		if (send(sender->fd, &byte, 1, 0) == 1)
			sender->sent = 1;
		else
			sender->sent = -1;
	}
	return NULL;
}

static int cmsg_ucred(struct msghdr *msg, int type, struct ucred *out)
{
	struct cmsghdr *cmsg;

	for (cmsg = CMSG_FIRSTHDR(msg); cmsg; cmsg = CMSG_NXTHDR(msg, cmsg)) {
		if (cmsg->cmsg_level != SOL_SOCKET || cmsg->cmsg_type != type)
			continue;
		if (cmsg->cmsg_len < CMSG_LEN(sizeof(*out)))
			return -1;
		memcpy(out, CMSG_DATA(cmsg), sizeof(*out));
		return 1;
	}
	return 0;
}

int main(void)
{
	char kind[16];
	int fds[2];
	int on = 1;
	int thread_rc;
	int thread_err;
	int get_rc;
	int get_err;
	int get_val = -1;
	socklen_t get_len = sizeof(get_val);
	struct sender sender;
	pthread_t thread;
	int leader_cmsg = 0;
	int thread_cmsg = 0;
	unsigned int leader_ucred = 0;
	unsigned int thread_ucred = 0;
	int trunc = 0;
	int failed = 0;
	char byte;
	struct ucred leader;
	struct ucred thread_cred;
	union {
		char buf[CMSG_SPACE(sizeof(struct ucred)) * 2];
		struct cmsghdr align;
	} control;
	struct iovec iov;
	struct msghdr msg;
	ssize_t nread;

	if (read_kind(kind, sizeof(kind)) != 0) {
		die_line("passcred.kernel is missing");
		return 1;
	}
	if (socketpair(AF_UNIX, SOCK_DGRAM, 0, fds) != 0) {
		die_line("socketpair");
		return 1;
	}

	thread_rc = setsockopt(fds[0], SOL_SOCKET, SO_PASSCRED_THREAD_NUM, &on,
			       sizeof(on));
	thread_err = thread_rc == 0 ? 0 : errno;
	get_rc = getsockopt(fds[0], SOL_SOCKET, SO_PASSCRED_THREAD_NUM, &get_val,
			    &get_len);
	get_err = get_rc == 0 ? 0 : errno;
	if (get_rc != 0)
		get_val = -1;

	memset(&sender, 0, sizeof(sender));
	sender.fd = fds[1];
	sender.send_byte = thread_rc == 0;
	if (sender.send_byte) {
		if (setsockopt(fds[0], SOL_SOCKET, SO_PASSCRED, &on, sizeof(on)) != 0) {
			die_line("SO_PASSCRED");
			return 1;
		}
	}
	if (pthread_create(&thread, NULL, sender_thread, &sender) != 0) {
		die_line("pthread_create");
		return 1;
	}
	if (pthread_join(thread, NULL) != 0) {
		die_line("pthread_join");
		return 1;
	}
	if (sender.tid <= 0 || sender.pid <= 0 || sender.tid == sender.pid) {
		die_line("sender is not a non-leader thread");
		failed++;
	}
	if (sender.send_byte && sender.sent != 1) {
		die_line("send");
		failed++;
	}

	if (sender.sent == 1) {
		memset(&control, 0, sizeof(control));
		memset(&msg, 0, sizeof(msg));
		iov.iov_base = &byte;
		iov.iov_len = 1;
		msg.msg_iov = &iov;
		msg.msg_iovlen = 1;
		msg.msg_control = control.buf;
		msg.msg_controllen = sizeof(control.buf);
		nread = recvmsg(fds[0], &msg, 0);
		if (nread != 1) {
			die_line("recvmsg");
			failed++;
		} else {
			trunc = (msg.msg_flags & MSG_CTRUNC) ? 1 : 0;
			leader_cmsg = cmsg_ucred(&msg, SCM_CREDENTIALS, &leader);
			thread_cmsg = cmsg_ucred(&msg, SCM_CREDENTIALS_THREAD_NUM,
						 &thread_cred);
			if (leader_cmsg == 1) {
				leader_ucred = (unsigned int)leader.pid;
				printf("so-passcred-thread: cmsg level=%d type=%d pid=%u uid=%u gid=%u\n",
				       SOL_SOCKET, SCM_CREDENTIALS,
				       (unsigned int)leader.pid,
				       (unsigned int)leader.uid,
				       (unsigned int)leader.gid);
			}
			if (thread_cmsg == 1) {
				thread_ucred = (unsigned int)thread_cred.pid;
				printf("so-passcred-thread: cmsg level=%d type=%d pid=%u uid=%u gid=%u\n",
				       SOL_SOCKET, SCM_CREDENTIALS_THREAD_NUM,
				       (unsigned int)thread_cred.pid,
				       (unsigned int)thread_cred.uid,
				       (unsigned int)thread_cred.gid);
			}
		}
	}

	printf("so-passcred-thread: result kernel=%s opt=%d setsockopt=%d errno=%d getsockopt=%d tid=%d pid=%d leader_type=%d leader_ucred=%u thread_type=%d thread_ucred=%u trunc=%d\n",
	       kind, SO_PASSCRED_THREAD_NUM, thread_rc, thread_err, get_val,
	       sender.tid, sender.pid,
	       leader_cmsg == 1 ? SCM_CREDENTIALS : 0, leader_ucred,
	       thread_cmsg == 1 ? SCM_CREDENTIALS_THREAD_NUM : 0, thread_ucred,
	       trunc);

	if (strcmp(kind, "old") == 0) {
		if (thread_rc != -1 || thread_err != ENOPROTOOPT || get_val != -1 ||
		    get_err != ENOPROTOOPT || thread_cmsg != 0 || thread_ucred != 0 ||
		    leader_cmsg != 0)
			failed++;
	} else if (thread_rc != 0 || thread_err != 0 || get_val != 1 ||
		   thread_cmsg != 1 || thread_ucred != (unsigned int)sender.tid ||
		   leader_cmsg != 1 || leader_ucred != (unsigned int)sender.pid ||
		   trunc != 0 || sender.tid == sender.pid)
		failed++;

	close(fds[0]);
	close(fds[1]);
	return failed ? 1 : 0;
}
