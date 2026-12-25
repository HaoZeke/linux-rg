/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef _UAPI_LINUX_WARP_H
#define _UAPI_LINUX_WARP_H

/* Generic netlink family for the bounded W <-> U portal channel */
#define WARP_GENL_NAME		"warp"
#define WARP_GENL_VERSION	1

#define WARP_PORTAL_ORIGIN_MAX	256
#define WARP_PORTAL_FIELDS_MAX	512
#define WARP_PORTAL_SUBMIT_MAX	1024

/* Securityfs control paths */
#define WARP_SECFS_DIR		"/sys/kernel/security/warp"
#define WARP_SECFS_SEAL		"/sys/kernel/security/warp/seal"
#define WARP_SECFS_UNDERLAY	"/sys/kernel/security/warp/underlay"

/* Portal generic netlink commands (validated in warp netlink_send hook) */
enum warp_portal_cmd {
	WARP_PORTAL_UNSPEC = 0,
	WARP_PORTAL_GET = 1,
	WARP_PORTAL_SUBMIT = 2,
	WARP_PORTAL_STATUS = 3,
	__WARP_PORTAL_CMD_MAX,
};
#define WARP_PORTAL_CMD_MAX	(__WARP_PORTAL_CMD_MAX - 1)

/* Portal state reported by WARP_PORTAL_GET and WARP_PORTAL_STATUS */
enum warp_portal_state {
	WARP_PORTAL_STATE_NONE = 0,
	WARP_PORTAL_STATE_REQUIRED = 1,
	WARP_PORTAL_STATE_SUBMITTED = 2,
	WARP_PORTAL_STATE_READY = 3,
};

/* Generic netlink attributes for the warp portal family */
enum warp_portal_attr {
	WARP_ATTR_UNSPEC = 0,
	WARP_ATTR_PORTAL_STATE,		/* u32: enum warp_portal_state */
	WARP_ATTR_PORTAL_ORIGIN,	/* NUL-terminated string, <= WARP_PORTAL_ORIGIN_MAX */
	WARP_ATTR_PORTAL_FIELDS,	/* NUL-terminated field-name list, <= WARP_PORTAL_FIELDS_MAX */
	WARP_ATTR_PORTAL_VALUES,	/* NUL-terminated submitted values, <= WARP_PORTAL_SUBMIT_MAX */
	WARP_ATTR_ASSOCIATED,		/* u8: underlay link associated (0/1) */
	WARP_ATTR_TUNNEL_UP,		/* u8: outer tunnel up (0/1) */
	WARP_ATTR_SUBMIT_SEQ,		/* u64: monotonic submission sequence */
	WARP_ATTR_PAD,			/* internal 64-bit alignment pad */
	__WARP_ATTR_MAX,
};
#define WARP_ATTR_MAX		(__WARP_ATTR_MAX - 1)

#endif /* _UAPI_LINUX_WARP_H */
