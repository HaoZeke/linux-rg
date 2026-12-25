/* The same decision the BPF program calls. No kernel and no privileges. */
#include "netlink_gate.h"

#include <stdio.h>

static int failures;

static void expect(const char *name, int got, int want)
{
	if (got == want)
		return;
	fprintf(stderr, "FAIL: %s got %d want %d\n", name, got, want);
	failures++;
}

static struct nl_gate_query query(unsigned int uid, unsigned int protocol,
				  unsigned int type, unsigned int kern,
				  unsigned int is_send, unsigned int allow,
				  unsigned int enabled)
{
	struct nl_gate_query q = {
		.uid = uid,
		.protocol = protocol,
		.nlmsg_type = type,
		.kern = kern,
		.is_send = is_send,
		.allow_bin = allow,
		.enabled = enabled,
	};

	return q;
}

int main(void)
{
	struct nl_gate_query q;

	q = query(1000, NL_GATE_UEVENT, 0, 0, 0, 0, 0);
	expect("disabled", nl_gate_decide(&q), NL_GATE_ALLOW);
	q = query(0, NL_GATE_UEVENT, 0, 0, 0, 0, 1);
	expect("root uevent", nl_gate_decide(&q), NL_GATE_ALLOW);
	q = query(1000, NL_GATE_UEVENT, 0, 0, 0, 1, 1);
	expect("allowlisted uevent", nl_gate_decide(&q), NL_GATE_ALLOW);
	q = query(1000, NL_GATE_UEVENT, 0, 0, 0, 0, 1);
	expect("uevent", nl_gate_decide(&q), NL_GATE_DENY_UEVENT);
	q = query(1000, NL_GATE_ROUTE, NL_GATE_GETNEIGH, 0, 1, 0, 1);
	expect("neighbor", nl_gate_decide(&q), NL_GATE_DENY_NEIGH);
	q = query(0, NL_GATE_ROUTE, NL_GATE_GETNEIGH, 0, 1, 0, 1);
	expect("root neighbor", nl_gate_decide(&q), NL_GATE_ALLOW);
	q = query(1000, NL_GATE_ROUTE, 28, 0, 1, 0, 1);
	expect("new neighbor", nl_gate_decide(&q), NL_GATE_ALLOW);
	q = query(1000, 16, NL_GATE_GETNEIGH, 0, 1, 0, 1);
	expect("other family", nl_gate_decide(&q), NL_GATE_ALLOW);
	q = query(1000, NL_GATE_UEVENT, 0, 1, 0, 0, 1);
	expect("kernel socket", nl_gate_decide(&q), NL_GATE_ALLOW);
	if (NL_GATE_ROUTE != 0 || NL_GATE_UEVENT != 15 || NL_GATE_GETNEIGH != 30) {
		fprintf(stderr, "FAIL: netlink numbers\n");
		failures++;
	}
	return failures ? 1 : 0;
}
