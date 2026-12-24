/*
 * A shared library with one short function on each of PAGES pages of text. A
 * walk over them in random order needs one instruction TLB entry for each page,
 * or one for four pages where the processor joins them. The functions begin at
 * different offsets, so that they do not share one set of the L1 cache.
 */
	.text
	.balign 4096
	.globl pages
	.type pages, @function
pages:
	.set page, 0
	.rept PAGES
	.org pages + page * 4096 + (page % 61) * 64, 0xcc
	lea 1(%rdi), %rax
	ret
	.set page, page + 1
	.endr
	.org pages + PAGES * 4096, 0xcc
	.size pages, . - pages

	.section .rodata
	.globl page_count
	.type page_count, @object
	.balign 8
page_count:
	.quad PAGES
	.size page_count, 8

	.section .note.GNU-stack, "", @progbits
