#!/usr/bin/env bash
# Check what a guest of ci/slab-canary/run.sh printed.
#
#   ci/slab-canary/check.sh KIND LOG
#
# KIND is stock for a kernel without canaries, canary for one with them, debug
# for one with them and slab_debug=FZPU slab_merge, and kasan for one with them
# and KASAN.
set -euo pipefail
export LC_ALL=C

usage='usage: ci/slab-canary/check.sh KIND LOG'
kind=${1:?$usage}
log=${2:?$usage}

die() {
	printf 'FAIL: %s\n' "$1" >&2
	exit 1
}

has() {
	grep -qE "$1" "$log" || die "$2, see $log"
}

# Everything up to the first misuse has to be free of faults.
no_fault() {
	local part
	part=$(sed '/guest: case overflow$/,$d' "$log")
	if grep -nE '\] WARNING:|BUG:|kernel BUG|KASAN:|UBSAN:|Oops|INFO: (task|rcu)' <<<"$part" >&2; then
		die "the kernel reported a fault, see $log"
	fi
	has 'slab-canary: a reader used 200 objects after kfree_rcu\(\)' "kfree_rcu() was not tested"
	has 'slab-canary: a bulk allocation without free pages failed' "no bulk allocation failed"
	has 'slab-canary: a bulk allocation of 2048 objects after it worked' "bulk allocation did not recover"
	has 'slab-canary: [0-9]+ operations of 8 threads on 4 CPUs and 2 nodes, [1-9][0-9]* moves to another CPU, [1-9][0-9]* frees from another node' \
		"the load on two nodes did not run"
}

# KASAN allows the size that kmalloc() was asked for and not all of ksize().
wrote_ksize() {
	has 'slab-canary: wrote all of ksize\(\) for' "ksize() was not tested"
}

# killed CASE MESSAGE: the case printed the message and its task died.
killed() {
	local part
	part=$(sed -n "/guest: case $1\$/,/guest: case $1 ended/p" "$log")
	grep -qE "$2" <<<"$part" || die "case $1 did not print '$2', see $log"
	grep -q 'kernel BUG at mm/slub.c' <<<"$part" || die "case $1 is no BUG, see $log"
	if grep -qE "guest: case $1 ended with status 0\$" <<<"$part"; then
		die "case $1 went on after the BUG, see $log"
	fi
}

# went_on CASE MESSAGE: the case printed the message and ended.
went_on() {
	local part
	part=$(sed -n "/guest: case $1\$/,/guest: case $1 ended/p" "$log")
	grep -qE "$2" <<<"$part" || die "case $1 did not print '$2', see $log"
	grep -qE "guest: case $1 ended with status 0\$" <<<"$part" ||
		die "case $1 did not end, see $log"
}

has 'guest: version Linux version 7\.4\.' "the guest is not Linux 7.4"
has 'guest: done$' "the cases did not end"
has 'ok [0-9]+ slub_test$' "the KUnit tests of SLUB did not pass"
no_fault

case $kind in
stock)
	wrote_ksize
	went_on zero-byte 'neighbor was 0x56 and is 0x00'
	went_on zero-byte 'the free returned and noticed nothing'
	went_on overflow 'neighbor was 0x56 and is 0x41'
	went_on overflow 'the free returned and noticed nothing'
	went_on late-overflow 'the allocations returned and noticed nothing'
	went_on usercopy 'the copy returned and noticed nothing'
	went_on double-free '2 of the next 64 allocations got that same object'
	went_on free-page 'kfree\(\) returned'
	went_on wrong-cache 'the free returned'
	echo "ok: without canaries the kernel does not notice an overflow or a double free, and goes on after a bad free"
	;;
canary)
	wrote_ksize
	has 'slab-canary: of 16 words 16 are distinct and 16 are random with a first byte of zero' \
		"the words are no canaries"
	has 'slab-canary: word \^ swab\(address\) is the number of its cache in 16 of 16, and the caches have different numbers' \
		"the words do not come from the numbers of their caches"
	went_on zero-byte 'neighbor was 0x56 and is 0x56'
	went_on zero-byte 'the free returned and noticed nothing'
	killed overflow 'canary of object .* in cache canary_test_a overwritten, bytes 0x01, expected allocated'
	killed late-overflow 'canary of object .* in cache canary_test_a overwritten, bytes 0x01, expected free in a (sheaf|slab)'
	killed usercopy 'canary of object .* in cache canary_test_a overwritten, bytes 0x01, expected allocated'
	killed double-free 'canary of object .* in cache canary_test_a: the object is free in a (sheaf|slab), expected allocated'
	killed free-page 'SLUB: kfree: free of invalid pointer'
	killed wrong-cache 'SLUB: canary_test_b: free of invalid pointer'
	echo "ok: every misuse of a slab object ends in a BUG, and the uses before it do not"
	;;
debug)
	wrote_ksize
	has 'slab_merge has no effect with CONFIG_SLAB_CANARY' "slab_merge was not refused"
	echo "ok: the canaries work with slab_debug=FZPU, and slab_merge is refused"
	;;
kasan)
	has 'guest: KASAN is on$' "the guest has no KASAN"
	echo "ok: the canaries work with KASAN"
	;;
*)
	die "KIND must be stock, canary, debug or kasan"
	;;
esac
