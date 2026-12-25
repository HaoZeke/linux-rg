/* Static helper for the warp guest. Sends one UDP payload twelve times. */
#include <arpa/inet.h>
#include <netinet/in.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

int main(int argc, char **argv)
{
	struct sockaddr_in to;
	int fd, i, n;

	if (argc != 4)
		return 2;
	fd = socket(AF_INET, SOCK_DGRAM, 0);
	if (fd < 0)
		return 1;
	memset(&to, 0, sizeof to);
	to.sin_family = AF_INET;
	to.sin_port = htons(atoi(argv[2]));
	if (inet_pton(AF_INET, argv[1], &to.sin_addr) != 1)
		return 1;
	n = (int)strlen(argv[3]);
	for (i = 0; i < 12; i++) {
		if (sendto(fd, argv[3], n, 0,
			   (struct sockaddr *)&to, sizeof to) != n)
			return 1;
		if (i + 1 < 12)
			sleep(1);
	}
	return 0;
}
