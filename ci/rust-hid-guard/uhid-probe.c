/* Attach one HID device through /dev/uhid and tell what the kernel makes of it.
 *
 *   uhid-probe [-x COMMAND] CASE
 *
 * CASE is an entry of cases[]. The device is created with UHID_CREATE2, and the
 * HID bus probes it at once. When no driver took it, the program binds it to
 * hid-generic by hand, because that write returns the error of the probe. When a
 * driver did take it, the program sends one input report and waits for the event
 * of it at /dev/input. COMMAND runs between the first probe and these steps, with
 * the name of the device in $HID_DEVICE.
 *
 * The exit status is 0 for both answers, and 1 when there is no answer.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <linux/uhid.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define VENDOR 0x1209
#define PRODUCT 0x0066
#define DEVICES "/sys/bus/hid/devices"
#define BIND "/sys/bus/hid/drivers/hid-generic/bind"

/* The mouse of the boot protocol, HID 1.11 appendix B.2, up to its last End
 * Collection. */
#define MOUSE_OPEN \
	0x05, 0x01, 0x09, 0x02, 0xa1, 0x01, 0x09, 0x01, 0xa1, 0x00, \
	0x05, 0x09, 0x19, 0x01, 0x29, 0x03, 0x15, 0x00, 0x25, 0x01, \
	0x95, 0x03, 0x75, 0x01, 0x81, 0x02, 0x95, 0x01, 0x75, 0x05, \
	0x81, 0x01, 0x05, 0x01, 0x09, 0x30, 0x09, 0x31, 0x15, 0x81, \
	0x25, 0x7f, 0x75, 0x08, 0x95, 0x02, 0x81, 0x06, 0xc0
#define MOUSE MOUSE_OPEN, 0xc0

/* Eight modifier keys and an array of six keys, as in appendix B.1. */
#define KEYS \
	0x05, 0x07, 0x19, 0xe0, 0x29, 0xe7, 0x15, 0x00, 0x25, 0x01, \
	0x75, 0x01, 0x95, 0x08, 0x81, 0x02, 0x95, 0x01, 0x75, 0x08, \
	0x81, 0x01, 0x95, 0x06, 0x75, 0x08, 0x15, 0x00, 0x25, 0x65, \
	0x19, 0x00, 0x29, 0x65, 0x81, 0x00

#define BYTES(...) { __VA_ARGS__ }, sizeof((__u8[]) { __VA_ARGS__ })
#define MOVES BYTES(0x00, 0x05, 0x00), EV_REL, REL_X, 5
#define TYPES BYTES(0x00, 0x00, 0x04), EV_KEY, KEY_A, 1

static const struct {
	const char *name;
	__u8 rdesc[128];
	size_t rdesc_size;
	__u8 report[8];
	size_t report_size;
	int type, code, value;
} cases[] = {
	{ "mouse", BYTES(MOUSE), MOVES },
	/* Application collection Generic Desktop, Keyboard. */
	{ "keyboard", BYTES(0x05, 0x01, 0x09, 0x06, 0xa1, 0x01, KEYS, 0xc0), TYPES },
	/* The same keys in an application collection of a mouse. */
	{ "keys-in-mouse", BYTES(0x05, 0x01, 0x09, 0x02, 0xa1, 0x01, KEYS, 0xc0), TYPES },
	/* Joystick with two axes. */
	{ "joystick", BYTES(0x05, 0x01, 0x09, 0x04, 0xa1, 0x01, 0x09, 0x30, 0x09, 0x31,
			    0x15, 0x81, 0x25, 0x7f, 0x75, 0x08, 0x95, 0x02, 0x81, 0x02,
			    0xc0), BYTES(0x40, 0x00), EV_ABS, ABS_X, 0x40 },
	/* Logical Maximum of two bytes with one byte left. */
	{ "short-item", BYTES(MOUSE, 0x26, 0xff), MOVES },
	/* A long item of 16 bytes with one byte left. */
	{ "long-item", BYTES(MOUSE, 0xfe, 0x10, 0x00, 0x00), MOVES },
	{ "extra-end", BYTES(MOUSE, 0xc0), MOVES },
	{ "missing-end", BYTES(MOUSE_OPEN), MOVES },
	/* 17 collections inside each other. */
	{ "deep-nesting", BYTES(MOUSE,
				0xa0, 0xa0, 0xa0, 0xa0, 0xa0, 0xa0, 0xa0, 0xa0, 0xa0,
				0xa0, 0xa0, 0xa0, 0xa0, 0xa0, 0xa0, 0xa0, 0xa0,
				0xc0, 0xc0, 0xc0, 0xc0, 0xc0, 0xc0, 0xc0, 0xc0, 0xc0,
				0xc0, 0xc0, 0xc0, 0xc0, 0xc0, 0xc0, 0xc0, 0xc0), MOVES },
	{ "extra-pop", BYTES(0xb4, MOUSE), MOVES },
	{ "missing-pop", BYTES(0xa4, MOUSE), MOVES },
	/* Report Size 0x10000 times Report Count 0x10000 is 0 in 32 bits. */
	{ "size-overflow", BYTES(MOUSE_OPEN, 0x77, 0x00, 0x00, 0x01, 0x00,
				 0x97, 0x00, 0x00, 0x01, 0x00, 0x81, 0x01, 0xc0), MOVES },
};

static void fail(const char *what)
{
	perror(what);
	exit(1);
}

/* Finds the device by its IDs. The rest of its name is a counter. */
static int find_device(char *name, size_t size)
{
	char prefix[16];
	struct dirent *entry;
	int found = 0;
	DIR *dir = opendir(DEVICES);

	if (!dir)
		fail(DEVICES);
	snprintf(prefix, sizeof(prefix), "%04X:%04X:%04X.", BUS_USB, VENDOR, PRODUCT);
	while (!found && (entry = readdir(dir)))
		if (!strncmp(entry->d_name, prefix, strlen(prefix))) {
			snprintf(name, size, "%s", entry->d_name);
			found = 1;
		}
	closedir(dir);
	return found;
}

static int has_driver(const char *device)
{
	char path[512];

	snprintf(path, sizeof(path), DEVICES "/%s/driver", device);
	return access(path, F_OK) == 0;
}

/* The errno of the probe, or 0. */
static int bind_device(const char *device)
{
	int error = 0, fd = open(BIND, O_WRONLY);

	if (fd < 0)
		fail(BIND);
	if (write(fd, device, strlen(device)) < 0)
		error = errno;
	close(fd);
	return error;
}

/* Opens /dev/input/eventN of DEVICE, or returns -1 when there is none yet. */
static int open_event(const char *device)
{
	char path[600];
	struct dirent *input, *entry;
	DIR *inputs, *dir;
	int fd = -1;

	snprintf(path, sizeof(path), DEVICES "/%s/input", device);
	inputs = opendir(path);
	if (!inputs)
		return -1;
	while (fd < 0 && (input = readdir(inputs))) {
		if (strncmp(input->d_name, "input", 5))
			continue;
		snprintf(path, sizeof(path), DEVICES "/%s/input/%.64s", device, input->d_name);
		dir = opendir(path);
		while (dir && fd < 0 && (entry = readdir(dir)))
			if (!strncmp(entry->d_name, "event", 5)) {
				snprintf(path, sizeof(path), "/dev/input/%.64s", entry->d_name);
				fd = open(path, O_RDONLY | O_NONBLOCK);
			}
		if (dir)
			closedir(dir);
	}
	closedir(inputs);
	return fd;
}

/* Sends the report of the case until its event arrives. The core drops reports
 * while the probe is still running. */
static int event_arrives(int uhid, int event, size_t n)
{
	struct uhid_event ev = { .type = UHID_INPUT2 };
	struct pollfd pfd = { .fd = event, .events = POLLIN };
	struct input_event in;
	int i;

	ev.u.input2.size = cases[n].report_size;
	memcpy(ev.u.input2.data, cases[n].report, cases[n].report_size);
	for (i = 0; i < 20; i++) {
		if (write(uhid, &ev, sizeof(ev)) != sizeof(ev))
			fail("UHID_INPUT2");
		while (poll(&pfd, 1, 200) > 0)
			while (read(event, &in, sizeof(in)) == sizeof(in))
				if (in.type == cases[n].type && in.code == cases[n].code &&
				    in.value == cases[n].value)
					return 1;
	}
	return 0;
}

static void create(int uhid, size_t n)
{
	struct uhid_event ev = { .type = UHID_CREATE2 };

	snprintf((char *)ev.u.create2.name, sizeof(ev.u.create2.name), "uhid-probe %s",
		 cases[n].name);
	ev.u.create2.rd_size = cases[n].rdesc_size;
	ev.u.create2.bus = BUS_USB;
	ev.u.create2.vendor = VENDOR;
	ev.u.create2.product = PRODUCT;
	memcpy(ev.u.create2.rd_data, cases[n].rdesc, cases[n].rdesc_size);
	if (write(uhid, &ev, sizeof(ev)) != sizeof(ev))
		fail("UHID_CREATE2");
}

/* The kernel adds the device from a worker. A driver that takes it starts it,
 * and uhid passes that on. A driver that does not is silent, so wait. */
static int wait_for_start(int uhid)
{
	struct pollfd pfd = { .fd = uhid, .events = POLLIN };
	struct uhid_event ev;

	while (poll(&pfd, 1, 2000) > 0)
		if (read(uhid, &ev, sizeof(ev)) > 0 && ev.type == UHID_START)
			return 1;
	return 0;
}

int main(int argc, char **argv)
{
	const char *command = NULL;
	char device[256];
	int opt, uhid, event = -1, error, tries;
	size_t n;

	while ((opt = getopt(argc, argv, "x:")) != -1) {
		if (opt != 'x')
			return 1;
		command = optarg;
	}
	for (n = 0; n < sizeof(cases) / sizeof(cases[0]); n++)
		if (optind == argc - 1 && !strcmp(cases[n].name, argv[optind]))
			break;
	if (n == sizeof(cases) / sizeof(cases[0])) {
		fprintf(stderr, "usage: uhid-probe [-x COMMAND] CASE\n");
		return 1;
	}

	uhid = open("/dev/uhid", O_RDWR | O_CLOEXEC);
	if (uhid < 0)
		fail("/dev/uhid");
	create(uhid, n);
	wait_for_start(uhid);
	if (!find_device(device, sizeof(device))) {
		fprintf(stderr, "%s: the device is not on the HID bus\n", cases[n].name);
		return 1;
	}

	if (command) {
		printf("%s: %s, then: %s\n", cases[n].name,
		       has_driver(device) ? "attached" : "refused", command);
		fflush(stdout);
		setenv("HID_DEVICE", device, 1);
		if (system(command) != 0) {
			fprintf(stderr, "the command failed\n");
			return 1;
		}
	}

	if (!has_driver(device)) {
		error = bind_device(device);
		if (error) {
			printf("%s: refused, -%s (%s)\n", cases[n].name, strerrorname_np(error),
			       strerror(error));
			return 0;
		}
	}
	for (tries = 0; tries < 50 && (event = open_event(device)) < 0; tries++)
		usleep(100000);
	if (event < 0) {
		printf("%s: attached without an input device\n", cases[n].name);
		return 0;
	}
	printf("%s: attached, its report %s\n", cases[n].name,
	       !event_arrives(uhid, event, n) ? "is lost" :
	       cases[n].type == EV_KEY ? "types the letter A" : "moves an axis");
	return 0;
}
