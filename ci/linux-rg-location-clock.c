/* Samples the clocks the location auditor compares.
 * realtime, tai, and boottime are seconds. ntp_* comes from adjtimex.
 * The kernel timex struct has no NTP stratum and no refid.
 * When STA_NANO is set, timex.offset is nanoseconds. The auditor's
 * threshold is in microseconds, so the value printed here is always
 * microseconds. maxerror stays in microseconds either way.
 *
 * linux-rg-location-clock --offset-usec STATUS OFFSET
 * prints that conversion and does not call adjtimex.
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/timex.h>

#ifndef STA_NANO
#define STA_NANO 0x2000
#endif

static long long offset_to_usec(int status, long long offset)
{
	if (status & STA_NANO)
		return offset / 1000;
	return offset;
}

static int print_offset_usec(const char *status_text, const char *offset_text)
{
	char *end;
	long status;
	long long offset;

	errno = 0;
	status = strtol(status_text, &end, 0);
	if (end == status_text || *end != '\0' || errno != 0)
		return 2;
	errno = 0;
	end = NULL;
	offset = strtoll(offset_text, &end, 0);
	if (end == offset_text || *end != '\0' || errno != 0)
		return 2;
	printf("%lld\n", offset_to_usec((int)status, offset));
	return 0;
}

static void put_clock(const char *name, clockid_t id)
{
	struct timespec ts;

	if (clock_gettime(id, &ts) != 0) {
		printf("%s missing\n", name);
		return;
	}
	printf("%s %lld\n", name, (long long)ts.tv_sec);
}

int main(int argc, char **argv)
{
	struct timex tx;
	int state;

	if (argc == 4 && strcmp(argv[1], "--offset-usec") == 0)
		return print_offset_usec(argv[2], argv[3]);

	put_clock("realtime", CLOCK_REALTIME);
	put_clock("tai", CLOCK_TAI);
	put_clock("boottime", CLOCK_BOOTTIME);

	memset(&tx, 0, sizeof(tx));
	state = adjtimex(&tx);
	if (state < 0) {
		printf("ntp_status missing\n");
		return 1;
	}
	printf("ntp_status %d\n", tx.status);
	printf("ntp_offset_usec %lld\n",
	       offset_to_usec(tx.status, (long long)tx.offset));
	printf("ntp_maxerror_usec %lld\n", (long long)tx.maxerror);
	printf("ntp_tai %d\n", tx.tai);
	return 0;
}
