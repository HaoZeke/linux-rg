/* Samples the clocks the location auditor compares.
 * realtime, tai, and boottime are seconds. ntp_* comes from adjtimex.
 * The kernel timex struct has no NTP stratum and no refid.
 */
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <sys/timex.h>

static void put_clock(const char *name, clockid_t id)
{
	struct timespec ts;

	if (clock_gettime(id, &ts) != 0) {
		printf("%s missing\n", name);
		return;
	}
	printf("%s %lld\n", name, (long long)ts.tv_sec);
}

int main(void)
{
	struct timex tx;
	int state;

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
	printf("ntp_offset_usec %lld\n", (long long)tx.offset);
	printf("ntp_maxerror_usec %lld\n", (long long)tx.maxerror);
	printf("ntp_tai %d\n", tx.tai);
	return 0;
}
