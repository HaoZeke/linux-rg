/* Static helper for the warp guest. Sends three UDP datagrams, or three
 * UDP datagrams whose IPv4 source address is the one the caller chose.
 */
#include <arpa/inet.h>
#include <netinet/in.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static int port_of(const char *text)
{
	char *end = NULL;
	long value;

	if (text == NULL || text[0] == '\0')
		return -1;
	value = strtol(text, &end, 10);
	if (end == text || *end != '\0' || value <= 0 || value > 65535)
		return -1;
	return (int)value;
}

static int send_udp(const char *dest, int port, const char *payload)
{
	struct sockaddr_in to;
	int fd, i, length;

	fd = socket(AF_INET, SOCK_DGRAM, 0);
	if (fd < 0)
		return 1;
	memset(&to, 0, sizeof to);
	to.sin_family = AF_INET;
	to.sin_port = htons((unsigned short)port);
	if (inet_pton(AF_INET, dest, &to.sin_addr) != 1)
		return 1;
	length = (int)strlen(payload);
	for (i = 0; i < 3; i++) {
		if (sendto(fd, payload, (size_t)length, 0,
			   (struct sockaddr *)&to, sizeof to) != length)
			return 1;
	}
	close(fd);
	return 0;
}

static unsigned checksum(const unsigned char *bytes, int length)
{
	unsigned sum = 0;
	int i;

	for (i = 0; i + 1 < length; i += 2)
		sum += ((unsigned)bytes[i] << 8) | bytes[i + 1];
	if (length & 1)
		sum += (unsigned)bytes[length - 1] << 8;
	while (sum >> 16)
		sum = (sum & 0xffffu) + (sum >> 16);
	return (~sum) & 0xffffu;
}

static int send_spoof(const char *source, const char *dest, const char *payload)
{
	unsigned char packet[128];
	struct sockaddr_in to;
	int fd, one, i, length, total;

	length = (int)strlen(payload);
	total = 20 + 8 + length;
	if (total > (int)sizeof packet)
		return 1;
	memset(packet, 0, sizeof packet);
	packet[0] = 0x45;
	packet[2] = (unsigned char)((total >> 8) & 0xff);
	packet[3] = (unsigned char)(total & 0xff);
	packet[4] = 0x77;
	packet[5] = 0x77;
	packet[8] = 64;
	packet[9] = 17;
	if (inet_pton(AF_INET, source, packet + 12) != 1)
		return 1;
	if (inet_pton(AF_INET, dest, packet + 16) != 1)
		return 1;
	{
		unsigned sum = checksum(packet, 20);

		packet[10] = (unsigned char)((sum >> 8) & 0xff);
		packet[11] = (unsigned char)(sum & 0xff);
	}
	packet[20] = 0;
	packet[21] = 9;
	packet[22] = 0;
	packet[23] = 9;
	packet[24] = (unsigned char)(((8 + length) >> 8) & 0xff);
	packet[25] = (unsigned char)((8 + length) & 0xff);
	memcpy(packet + 28, payload, (size_t)length);

	fd = socket(AF_INET, SOCK_RAW, IPPROTO_RAW);
	if (fd < 0)
		return 1;
	one = 1;
	if (setsockopt(fd, IPPROTO_IP, IP_HDRINCL, &one, sizeof one) != 0)
		return 1;
	memset(&to, 0, sizeof to);
	to.sin_family = AF_INET;
	if (inet_pton(AF_INET, dest, &to.sin_addr) != 1)
		return 1;
	for (i = 0; i < 3; i++) {
		if (sendto(fd, packet, (size_t)total, 0,
			   (struct sockaddr *)&to, sizeof to) != total)
			return 1;
	}
	close(fd);
	return 0;
}

int main(int argc, char **argv)
{
	int port;

	if (argc == 5 && strcmp(argv[1], "udp") == 0) {
		port = port_of(argv[3]);
		if (port < 0)
			return 2;
		return send_udp(argv[2], port, argv[4]);
	}
	if (argc == 5 && strcmp(argv[1], "spoof") == 0)
		return send_spoof(argv[2], argv[3], argv[4]);
	return 2;
}
