/* SPDX-License-Identifier: GPL-2.0-only */
/* The programs allowed to start a fine timing measurement. */
#ifndef LINUX_RG_SUPPLICANT_H
#define LINUX_RG_SUPPLICANT_H

#include "fence.h"

#ifndef __always_inline
#define __always_inline inline __attribute__((__always_inline__))
#endif

/* comm is FENCE_COMM bytes from bpf_get_current_comm(), NUL-terminated.
 * "wpa_supplicant" is 14 characters. "iwd" is 3. A longer or shorter name
 * is someone else.
 */
static __always_inline int fence_is_supplicant(const char *comm)
{
	if (comm[0] == 'w' && comm[1] == 'p' && comm[2] == 'a' && comm[3] == '_' &&
	    comm[4] == 's' && comm[5] == 'u' && comm[6] == 'p' && comm[7] == 'p' &&
	    comm[8] == 'l' && comm[9] == 'i' && comm[10] == 'c' && comm[11] == 'a' &&
	    comm[12] == 'n' && comm[13] == 't' && comm[14] == '\0')
		return 1;
	if (comm[0] == 'i' && comm[1] == 'w' && comm[2] == 'd' && comm[3] == '\0')
		return 1;
	return 0;
}

#endif
