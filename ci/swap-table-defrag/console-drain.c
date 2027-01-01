/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Block until the bytes already written to the console have left the
 * transmitter. poweroff prints on the same UART, and that printk lands
 * inside a line that is still queued.
 */
#include <errno.h>
#include <stdio.h>
#include <termios.h>
#include <unistd.h>

int main(void)
{
	if (tcdrain(STDOUT_FILENO) != 0 && errno != ENOTTY && errno != EINVAL) {
		perror("tcdrain");
		return 1;
	}
	return 0;
}
